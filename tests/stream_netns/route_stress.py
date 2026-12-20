#!/usr/bin/env python3
"""Стресс-тест CHAT-маршрутизации и автоматического восстановления на реальных процессах uTun."""

import argparse
from collections import Counter, deque
from contextlib import ExitStack
import csv
import gzip
from itertools import combinations
import json
import os
from pathlib import Path
import random
import subprocess
import sys
import time
import traceback

from network import Network
from route_transit import report_transit
from run import host_snapshot, stable_snapshot
from scenario import Agent
from topology import Node

CUT_BATCH_MS = range(1550, 2001, 50)


def pair(a, b):
    return (a, b) if a < b else (b, a)


def distances(graph, source):
    distance = {source: 0}
    queue = deque([source])
    while queue:
        node = queue.popleft()
        for peer in graph[node]:
            if peer not in distance:
                distance[peer] = distance[node] + 1
                queue.append(peer)
    return distance


def check_routes(states, blocked):
    """Эталон строим только из взаимных READY. Следуем выбору каждого роутера, независимо от объявленной цепочки."""
    graph = {src: set() for src in states}
    for src, state in states.items():
        for dst, ready in state["links"].items():
            if ready and states[dst]["links"].get(src) and pair(src, dst) not in blocked:
                graph[src].add(dst)

    issues = []
    for src, state in states.items():
        shortest = distances(graph, src)
        for dst in states:
            if dst == src:
                continue
            path = [src]
            while path[-1] != dst:
                here = path[-1]
                route = states[here]["routes"].get(dst)
                if not route:
                    if here != src or dst in shortest:
                        issues.append(("missing", dst, path))
                    break
                hop = route[0 if here == src else 1]
                path.append(hop)
                if hop not in graph[here]:
                    reason = "blocked" if pair(here, hop) in blocked else "not_ready"
                    issues.append((reason, dst, path))
                    break
                if hop in path[:-1]:
                    issues.append(("loop", dst, path))
                    break
            else:
                if len(path) - 1 != shortest[dst]:
                    issues.append(("longer", dst, path))

            if dst in state["routes"]:
                _, via, *advert = state["routes"][dst]
                chain = [src] + advert
                if (not advert or via != advert[0] or advert[-1] != dst or len(set(chain)) != len(chain)
                        or any(b not in graph[a] for a, b in zip(chain, advert))):
                    issues.append(("stale", dst, chain))
    return graph, issues


def replay_transit(states, graph, src, dst):
    """Независимый расчёт пути с исключением посещённых соседей по срезу таблиц."""
    path = [src]
    while path[-1] != dst:
        here = path[-1]
        entry = states[here]["routes"].get(dst)
        if not entry:
            return "missing", path
        via = entry[0 if here == src else 1]
        if via in path:
            choices = states[here]["alternatives"].get(dst, [])
            via = next((candidate for candidate in choices if candidate not in path), None)
            if via is None:
                return "prevented", path
        path.append(via)
        if via not in graph[here]:
            return "unavailable", path
    return "detour", path


def write_json(stream, obj):
    stream.write(json.dumps(obj, separators=(",", ":")) + "\n")


def loop_keys(issues):
    """Много источников могут упираться в один цикл. Сравниваем только цикл и его назначение."""
    keys = set()
    for reason, dst, path in issues:
        if reason == "loop":
            cycle = path[path.index(path[-1]):-1]
            i = cycle.index(min(cycle))
            keys.add((dst, tuple(cycle[i:] + cycle[:i])))
    return keys


class Stress:
    def __init__(self, net, args, stack):
        self.net = net
        self.db_root = None
        self.args = args
        self.rng = random.Random(args.seed)
        self.ips = {node.name: node.ip for node in net.nodes}
        self.agents = {}
        self.states = {}
        self.blocked = set()
        self.pending = {}
        self.closed = {}
        self.previous_loops = set()
        self.table_since = {}
        self.unready = {}
        self.one_sided = {}
        self.recovery_begin = self.recovery_end = None
        self.serial = 0
        self.phase = "join"
        self.start = time.monotonic_ns()
        self.changed = 0
        self.report = {"seed": args.seed, "nodes": args.nodes, "rounds": args.rounds, "interval_ms": args.interval_ms,
                       "start_ns": self.start, "slices": 0, "loops": 0, "loop_slices": 0, "path_errors": 0,
                       "delivered": 0, "rejected": 0, "failures": [], "phases": []}
        self.events = stack.enter_context((net.directory / "events.jsonl").open("w", buffering=1))
        self.frames = stack.enter_context(gzip.open(net.directory / "snapshots.jsonl.gz", "wt", compresslevel=1))
        self.csv = csv.writer(stack.enter_context((net.directory / "slices.csv").open("w", buffering=1, newline="")))
        self.csv.writerow("ms phase skew_ms ready_edges connected recovery loop_drops loop missing blocked not_ready stale longer".split())

    def ms(self):
        return (time.monotonic_ns() - self.start) // 1_000_000

    def event(self, kind, *, show=False, **detail):
        info = dict(ms=self.ms(), phase=self.phase, kind=kind, **detail)
        write_json(self.events, info)
        if show:
            print(f"{info['ms']:6} ms {self.phase} {kind} {detail}", flush=True)
        return info

    def fail(self, reason):
        self.report["failures"].append(reason)
        self.event("failure", show=True, reason=reason)

    def change(self, phase, blocked):
        # Одна транзакция на мосту. Ядро узнаёт о потере только по поведению сети.
        rules = "flush chain bridge stress links\n"
        if blocked:
            addresses = [f"{self.ips[a]} . {self.ips[b]}" for x, y in sorted(blocked) for a, b in ((x, y), (y, x))]
            rules += "add rule bridge stress links ip saddr . ip daddr { " + ", ".join(addresses) + " } counter drop\n"
        self.net.command("ra", ["nft", "-f", "-"], input=rules)
        self.phase = phase
        self.changed = self.ms()
        self.event("network", cut=sorted(blocked - self.blocked), opened=sorted(self.blocked - blocked))
        self.blocked = blocked
        self.report["phases"].append(dict(phase=phase, ms=self.changed))
        print(f"{self.changed:6} ms {phase} blocked={len(blocked)}", flush=True)

    def connect(self, edges):
        # Допуск одной пары не задерживает остальные. Отмечаем каждую смену причины ожидания.
        pending = dict.fromkeys(edges)
        start = self.ms()

        def connect_ready():
            for src, dst in list(pending):
                blockers = []
                for a, b in ((src, dst), (dst, src)):
                    if b not in self.states[a]["routes"]:
                        blockers.append((a, b, "route"))
                    if b in self.states[a]["denied"]:
                        blockers.append((a, b, "admission"))
                if blockers:
                    if blockers != pending[src, dst]:
                        pending[src, dst] = blockers
                        self.event("connect_wait", src=src, dst=dst, blockers=blockers)
                    continue
                self.event("connect", src=src, dst=dst, wait_ms=self.ms() - start, after_change_ms=self.ms() - self.changed)
                self.agents[src].rpc("route_connect", peer=self.agents[dst].ed25519)
                del pending[src, dst]
            return not pending

        if not connect_ready() and not self.wait("admitted", connect_ready, 15):
            self.event("admission_failed", show=True, blockers=list(pending.values()), requested=list(pending))
            raise RuntimeError(f"membership or route not ready: {pending}")

    def probes(self, edges):
        """Одновременно по одному запросу от каждого источника. Успехом считается только callback адресата."""
        batch = {}
        deferred = []
        for src, dst in edges:
            if src in batch:
                deferred.append((src, dst))
                continue
            self.serial += 1
            batch[src] = (dst, self.serial, time.monotonic_ns())
            self.agents[src].submit("route_probe", peer=self.agents[dst].ed25519, serial=self.serial)
        sent = set()
        for src, (dst, serial, ns) in batch.items():
            accepted = not self.agents[src].receive("route_probe", allow_wait=True)["rc"]
            self.event("probe", serial=serial, src=src, dst=dst, accepted=accepted, submitted_ms=(ns - self.start) // 1_000_000)
            if accepted:
                self.pending[serial] = (src, dst, ns, self.phase)
                sent.add(serial)
            else:
                self.report["rejected"] += 1
        if deferred:
            sent.update(self.probes(deferred))
        return sent

    def sample(self):
        for agent in self.agents.values():
            agent.submit("route_state")
        states = {name: agent.receive("route_state", record=False) for name, agent in self.agents.items()}
        ids = {s["self"]: name for name, s in states.items()}
        if not self.states:
            self.names = {a.ed25519: name for name, a in self.agents.items()}
            (self.net.directory / "nodes.json").write_text(json.dumps({
                name: dict(id=s["self"], ed=self.agents[name].ed25519, ip=self.ips[name]) for name, s in states.items()}, indent=2))
        stamps = [s["ns"] for s in states.values()]
        skew = round((max(stamps) - min(stamps)) / 1e6, 2)
        ms = self.ms()
        if skew > self.report.get("max_skew_ms", 0):
            self.report["max_skew_ms"] = skew
            self.report["slow_sample"] = dict(phase=self.phase, ms=ms,
                                              last=max(states, key=lambda n: states[n]["ns"]))
        delta = 0
        for name, s in states.items():
            old = self.states.get(name, {})
            s["links"] = {ids[k]: v for k, v in s["links"]}
            s["routes"] = {ids[k]: [ids.get(h, h) for h in hops] for k, hops in s["routes"].items()}
            s["denied"] = [ids[k] for k in s.get("denied", [])]
            s["alternatives"] = {ids[k]: [ids[h] for _, h in sorted(paths, key=lambda x: (x[0], self.agents[ids[x[1]]].ed25519))]
                                 for k, paths in s.get("alternatives", {}).items()}
            for field in ("short_misses", "prevented", "detours", "unsafe_tx"):
                diff = s.get(field, 0) - old.get(field, 0)
                if diff:
                    self.event(field, node=name, packets=diff)
                self.report[field] = self.report.get(field, 0) + diff
            if old.get("links") != s["links"] or old.get("recovery") != s["recovery"]:
                self.event("links", node=name, links=s["links"], recovery=s["recovery"])
            drops = s["loops"] - old.get("loops", 0)
            if drops:
                delta += drops
                event = self.event("router_loop", show=True, node=name, packets=drops, after_change_ms=ms - self.changed)
                self.report.setdefault("first_router_loop", event)
            errors = s["path_errors"] - old.get("path_errors", 0)
            if errors:
                self.event("path_errors", show=not self.report["path_errors"], node=name, packets=errors)
                self.report["path_errors"] += errors
            if s["errors"]:
                raise RuntimeError(f"{name} agent_errors={s['errors']}, see {name}/utun.log")
            for serial, ns, ed in s.pop("received"):
                if not serial:
                    self.closed[name, self.names[ed]] = ns
                    self.event("channel_closed", node=name, peer=self.names[ed], ns=ns)
                    continue
                probe = self.pending.get(serial)
                if not probe or probe[1] != name or self.agents[probe[0]].ed25519 != ed or ns < probe[2]:
                    self.fail(f"invalid or duplicate probe {serial} at {name}")
                    continue
                del self.pending[serial]
                self.report["delivered"] += 1
                elapsed = round((ns - probe[2]) / 1e6, 2)
                event = self.event("delivered", serial=serial, src=probe[0], dst=name, sent_phase=probe[3], elapsed_ms=elapsed)
                if elapsed > self.report.get("slowest_probe", {}).get("elapsed_ms", -1):
                    self.report["slowest_probe"] = event
        self.states = states
        self.graph, issues = check_routes(states, self.blocked)
        # Зависший READY виден и у невыбранного запасного соседа.
        asymmetric = {(a, b) for a, state in states.items() for b, ready in state["links"].items()
                      if ready and not states[b]["links"].get(a)}
        self.one_sided = {edge: self.one_sided.get(edge, ms) for edge in asymmetric}
        if self.one_sided:
            edge = min(self.one_sided, key=lambda e: (self.one_sided[e], e))
            since = self.one_sided[edge]
            if ms - since > self.report.get("longest_one_sided_ms", -1):
                self.report.update(longest_one_sided_ms=ms - since,
                                   one_sided=dict(edge=edge, phase=self.phase, since_ms=since, ms=ms))
        counts = Counter(i[0] for i in issues)
        self.report["slices"] += 1
        self.report["loops"] += delta
        # Один READY может опередить второй на несколько срезов. Выделяем длительный выбор такого пути.
        bad = Counter((path[-2], path[-1]) for reason, _, path in issues if reason == "not_ready")
        for edge in set(self.unready) - bad.keys():
            start = self.unready.pop(edge)
            if ms - start >= 1000:
                self.event("unready_end", edge=edge, duration_ms=ms - start)
        for (src, dst), pairs in bad.items():
            start = self.unready.setdefault((src, dst), ms)
            if ms - start >= 1000 and ms - start > self.report.get("longest_unready_ms", 0):
                detail = dict(edge=[src, dst], pairs=pairs, since_ms=start, local=states[src]["links"].get(dst),
                              remote=states[dst]["links"].get(src))
                if self.report.get("unready", {}).get("since_ms") != start:
                    self.event("unready", show=True, **detail)
                self.report.update(unready=detail, longest_unready_ms=ms - start)
        loops = loop_keys(issues)
        if self.previous_loops & loops and "repeated_loop" not in self.report:
            dst, cycle = min(self.previous_loops & loops)
            self.report["repeated_loop"] = self.event("repeated_loop", show=True, dst=dst, cycle=cycle)
        # Асинхронный WITHDRAW может временно замкнуть таблицы. Фактический возврат всегда фатален.
        # Не разрешаем затяжной цикл даже во время перестроения. На всех барьерах требуем чистых таблиц.
        self.table_since = {key: self.table_since.get(key, ms) for key in loops}
        if loops:
            key = min(loops, key=lambda k: (self.table_since[k], k))
            dst, cycle = key
            duration = ms - self.table_since[key]
            if duration > self.report.get("max_table_cycle_ms", -1):
                self.report["max_table_cycle_ms"] = duration
                self.report["longest_cycle"] = dict(phase=self.phase, dst=dst, cycle=cycle,
                                                     since_ms=self.table_since[key], ms=ms, skew_ms=skew)
            if duration >= 1000 and not self.report.get("stuck_cycle"):
                self.report["stuck_cycle"] = True
                self.fail(f"routing cycle {cycle} to {dst} persists for {duration} ms, sample skew {skew} ms")
            for reason, dst, path in issues:
                if reason == "loop":
                    result, actual = replay_transit(states, self.graph, path[0], dst)
                    self.event("cycle_replay", dst=dst, path=path, result=result, effective=actual)
        self.previous_loops = loops
        if counts["loop"]:
            self.report["loop_slices"] += 1
            _, dst, path = next(i for i in issues if i[0] == "loop")
            event = self.event("loop", show="first_loop" not in self.report, dst=dst, path=path, skew_ms=skew,
                               pairs=counts["loop"], after_change_ms=ms - self.changed)
            self.report.setdefault("first_loop", event)
        connected = len(distances(self.graph, next(iter(states))))
        self.csv.writerow([ms, self.phase, skew, sum(map(len, self.graph.values())) // 2, connected, sum(s["recovery"] for s in states.values()),
                           delta, *(counts[k] for k in ("loop", "missing", "blocked", "not_ready", "stale", "longer"))])
        write_json(self.frames, dict(ms=ms, phase=self.phase, skew_ms=skew, nodes=states, issues=issues))
        self.clean = not issues and not asymmetric and connected == len(states)

    def wait(self, label, predicate, seconds, *, poll=None, consecutive=1):
        deadline = time.monotonic() + seconds
        matched = 0
        while time.monotonic() < deadline:
            start = time.monotonic()
            self.sample()
            matched = matched + 1 if predicate() else 0
            if matched >= consecutive:
                self.event(label, show=True, after_change_ms=self.ms() - self.changed)
                return True
            if poll:
                poll()
            time.sleep(max(0, self.args.interval_ms / 1000 - (time.monotonic() - start)))
        self.fail(f"{self.phase} timed out waiting for {label} ({seconds}s)")
        return False

    def reset(self, serial):
        src, dst, ns, _ = self.pending[serial]
        return self.closed.get((src, dst), 0) > ns

    def verify(self, edges):
        # Сервис получает уведомление о сбросе канала. Старый запрос остаётся в статистике, повтор получает свой номер.
        for attempt in range(2):
            sent = self.probes(edges)
            if len(sent) != len(edges):
                self.fail(f"{self.phase} rejected verification probe")

            def finished():
                return self.clean and all(s not in self.pending or self.reset(s) for s in sent)

            if not self.wait("probe_result", finished, 10, consecutive=3):
                return
            edges = [self.pending[s][:2] for s in sorted(sent) if s in self.pending]
            if not edges:
                self.event("verified", show=True, after_change_ms=self.ms() - self.changed, retry=attempt)
                return
            self.event("reset_pending", show=True, pairs=edges)
        self.fail(f"{self.phase} repeated channel reset for {edges}")

    def prepare_lan(self):
        # Linux учитывает динамические ARP-записи всех netns в общем лимите.
        # При 50 участниках только попарные пробы создают до 2450 соседей.
        # Адреса veth постоянны. Внутри стенда закрепляем только соответствие IP → MAC.
        mac = {name: json.loads(self.net.command(name, ["ip", "-j", "link", "show", "dev", "eth0"]).stdout)[0]["address"]
               for name in self.ips}
        for name in self.ips:
            batch = "".join(f"neigh replace {ip} lladdr {mac[other]} nud permanent dev eth0\n"
                            for other, ip in self.ips.items() if other != name)
            self.net.command(name, ["ip", "-batch", "-"], input=batch)
        self.event("lan", show=True, permanent_neighbors=len(mac) * (len(mac) - 1))

    def start_group(self):
        self.net.command("ra", ["nft", "-f", "-"], input="add table bridge stress\n"
                         "add chain bridge stress links { type filter hook forward priority -100; policy accept; }\n")
        # Два независимых пути к n02, n04 получает данные через n01. Остальные связи выбирает сама группа.
        self.change("join", {pair(n, p) for n, excepted in [("n02", {"n01", "n03"}), ("n04", {"n01"})]
                             for p in self.ips if p != n and p not in excepted})
        for node in self.net.nodes:
            # На большой группе debug пишет каждую сериализацию NODEINFO, включая подавленные повторы.
            # INFO оставляет смены пути, отправленные объявления, READY и восстановление.
            diag = "[debug]\nbgp=info\netcp=info\nsocket=info\n"
            if self.args.trace:
                diag += "etcp_route=trace\ntraffic=trace\n"
            agent = Agent(self.net, node, Path(self.args.binary).resolve(), self.args.seed, False, False, extra_config=diag,
                          db_root=self.db_root)
            self.agents[node.name] = agent
            agent.rpc("route_init")
        owner = self.agents["n01"]
        owner.rpc("create")
        link = owner.rpc("invite", timeout=15)["link"]
        # Ограничиваем одновременные JOIN к владельцу. Иначе на большой группе истекает таймер приглашения.
        names = list(self.agents)
        for start in range(1, len(names), 5):
            wave = names[start:start + 5]
            for name in wave:
                self.agents[name].rpc("join", link=link)
            if not self.wait("joined", lambda: all(n in self.states["n01"]["routes"] for n in wave), 20, consecutive=3):
                return False
        if not self.wait("synced", lambda: all(len(s["routes"]) == self.args.nodes - 1 for s in self.states.values()), 60):
            return False
        triangle = [("n01", "n02"), ("n01", "n03"), ("n03", "n02")]
        self.connect(triangle)
        ready = self.wait("baseline", lambda: self.clean and all(b in self.graph[a] for a, b in triangle), 30, consecutive=3)
        if ready:
            self.verify([("n04", "n02"), ("n02", "n04")])
        return ready

    def cut_traffic(self, batch):
        # Одинаковая нагрузка при разных частотах срезов. Фиксируем, на сколько опоздал процесс стенда.
        elapsed = self.ms() - self.changed
        while batch < len(CUT_BATCH_MS) and elapsed >= CUT_BATCH_MS[batch]:
            due = CUT_BATCH_MS[batch]
            self.event("cut_batch", batch=batch, due_ms=due, late_ms=self.ms() - self.changed - due)
            self.probes([(n, "n02") for n in ("n04", "n01", "n03", "n05", "n06")])
            batch += 1
        return batch

    def withdraw(self):
        # Задержка с разбросом на выходах обоих посредников расширяет окно между DOWN и встречным WITHDRAW.
        for src in ("n01", "n03"):
            self.net.command(src, ["tc", "qdisc", "add", "dev", "eth0", "root", "netem", "delay", "300ms", "175ms",
                                   "seed", str(self.args.seed + int(src[1:]))])
        old = {("n01", "n02"), ("n02", "n03")}
        self.recovery_begin = self.agents["n02"].serial
        self.change("withdraw", self.blocked | old)
        self.report["cut_ms"] = self.changed

        def lost():
            return (not self.states["n02"]["links"]
                    and all("n02" not in self.states[n]["links"] for n in ("n01", "n03")))

        batch = 0

        def traffic():
            nonlocal batch
            batch = self.cut_traffic(batch)

        if self.wait("down", lost, 6, poll=traffic):
            self.report["down_ms"] = self.ms()
        down = self.ms()
        self.wait("end_isolation", lambda: batch == len(CUT_BATCH_MS) and self.ms() - down >= 160, 3, poll=traffic)
        # Первичные связи всё ещё заблокированы. Никаких ручных connect до проверки обхода.
        self.change("recovery", old)
        self.wait("alternate_ready", lambda: self.clean and self.graph["n02"] and not self.states["n02"]["recovery"], 18, consecutive=3)
        self.report["alternate"] = sorted(self.graph["n02"])
        self.verify([("n04", "n02"), ("n02", "n04")])
        self.recovery_end = self.agents["n02"].serial
        for src in ("n01", "n03"):
            self.net.command(src, ["tc", "qdisc", "del", "dev", "eth0", "root"])

    def churn(self, index):
        live = {pair(a, b) for a, peers in self.graph.items() for b in peers}
        total = max(1, self.args.nodes // 5)
        cut = set(self.rng.sample(sorted(live), min(len(live), total)))
        free = sorted(set(combinations(sorted(self.agents), 2)) - live)
        added = self.rng.sample(free, min(total, len(free)))
        self.change(f"churn-{index}", cut)
        self.probes(sorted(cut))
        self.connect(added)
        self.wait("down", lambda: all(b not in self.states[a]["links"] and a not in self.states[b]["links"] for a, b in cut), 7)
        self.wait("converged", lambda: self.clean and all(b in self.graph[a] for a, b in added), 12, consecutive=3)
        self.verify(sorted(cut))

    def run(self):
        if not self.start_group():
            return
        self.withdraw()
        for index in range(1, self.args.rounds + 1):
            self.churn(index)
        self.change("restore", set())
        order = self.rng.sample(sorted(self.agents), len(self.agents))
        self.verify(list(zip(order, order[1:] + order[:1])))
        self.wait("drained", lambda: self.clean and all(self.reset(s) for s in self.pending), 10, consecutive=3)
        pending = [dict(serial=s, src=a, dst=b, phase=phase, channel_reset=self.reset(s)) for s, (a, b, _, phase) in self.pending.items()]
        self.report.update(pending=pending, sent=self.serial, elapsed_ms=self.ms())

    def finish(self):
        if self.one_sided:
            self.fail(f"one-sided READY at end of test: {sorted(self.one_sided)}")
        if self.report.get("unsafe_tx"):
            self.fail(f"router selected {self.report['unsafe_tx']} visited hops at transmission")
        if self.pending:
            self.fail(f"{len(self.pending)} accepted probes not delivered, including resets")
        if self.report["loops"]:
            self.fail(f"router dropped {self.report['loops']} packets on repeated hops")
        if self.report["path_errors"]:
            self.fail(f"router rejected {self.report['path_errors']} packets with path errors")
        # Recovery может целиком пройти между срезами. Окно ограничено RPC до обрыва и до начала случайных подключений.
        stats, window = {}, Counter()
        for node in self.agents:
            counts = Counter()
            active = False
            with (self.net.directory / node / "utun.log").open(errors="replace") as log:
                for line in log:
                    if "lab: RPC" in line:
                        if "op=quit" in line:
                            break
                        if node == "n02":
                            if f"id={self.recovery_begin} op=" in line:
                                active = True
                            if f"id={self.recovery_end} op=" in line:
                                active = False
                    if "recovery " not in line:
                        continue
                    for action in ("attempt", "complete", "exhausted", "route"):
                        if f"recovery {action}:" in line:
                            counts[action] += 1
                            if active and (action != "route" or "restored=1" in line):
                                window[action] += 1
            if counts:
                stats[node] = counts
        self.report["recovery"] = stats
        if self.recovery_end is not None:
            self.report["recovery_window_n02"] = window
            if not all(window[k] for k in ("attempt", "complete", "route")):
                self.fail("n02 did not demonstrate automatic route recovery")
        self.report["pass"] = not self.report["failures"]


def inside(args):
    nodes = [Node(i, "a", f"192.0.2.{10 + i}", "192.0.2.1", None, 1) for i in range(1, args.nodes + 1)]
    net = Network(args.output, args.seed, args.host_netns, nodes, clean=True)
    with ExitStack() as stack:
        stack.callback(net.close)
        test = Stress(net, args, stack)
        try:
            test.report["sqlite_storage"] = "tmpfs" if args.tmpfs_db else "disk"
            if args.tmpfs_db:
                # Изолированное пространство монтирования живёт до завершения процессов этого прогона.
                test.db_root = net.directory / "sqlite"
                test.db_root.mkdir()
                subprocess.run(["mount", "-t", "tmpfs", "-o", "nodev,nosuid,noexec,mode=0700",
                                "tmpfs", str(test.db_root)], check=True)
                test.event("sqlite", show=True, storage="tmpfs")
            net.build()
            test.prepare_lan()
            test.run()
        except Exception as error:
            traceback.print_exc()
            test.fail(str(error))
        finally:
            for name, agent in test.agents.items():
                if agent.close():
                    test.fail(f"{name} exited with error")
        test.finish()
        if args.trace and (net.directory / "nodes.json").is_file():
            test.report["transit"] = report_transit(net.directory)
        (net.directory / "summary.json").write_text(json.dumps(test.report, indent=2) + "\n")
        return int(bool(test.report["failures"]))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, help="Новый каталог результатов")
    parser.add_argument("--binary", default=str(Path(__file__).with_name("stream_lab_node")))
    parser.add_argument("--nodes", type=int, default=30)
    parser.add_argument("--seed", type=int, default=61)
    parser.add_argument("--rounds", type=int, default=3, help="Число случайных перестроений после контрольного обрыва")
    parser.add_argument("--interval-ms", type=int, default=40)
    parser.add_argument("--trace", action="store_true", help="Журнал пакетов, очередей и подтверждений роутера")
    parser.add_argument("--tmpfs-db", action="store_true", help="Временные базы SQLite на tmpfs внутри изолированного стенда")
    parser.add_argument("--host-netns", help=argparse.SUPPRESS)
    args = parser.parse_args()
    if not 6 <= args.nodes <= 100 or args.rounds < 0 or not 10 <= args.interval_ms <= 200:
        parser.error("Нужно 6..100 узлов, неотрицательное число раундов и период 10..200 мс")
    if args.host_netns:
        if os.getpid() != 1 or not args.output:
            parser.error("Внутренний запуск требует отдельного PID namespace и каталога результатов")
        return inside(args)
    if not Path(args.binary).is_file():
        parser.error("Соберите stream_netns/stream_lab_node")
    if not args.output:
        args.output = Path(__file__).parent / "runs" / time.strftime("route-%Y%m%d-%H%M%S")
    args.output.mkdir(parents=True, exist_ok=False)
    before = host_snapshot()
    (args.output / "host-before.json").write_text(json.dumps(before, indent=2))
    try:
        return subprocess.call(["unshare", "--user", "--map-root-user", "--keep-caps", "--mount", "--net", "--pid", "--fork",
                                "--mount-proc", "--propagation", "private", "--kill-child", "--", sys.executable,
                                str(Path(__file__).resolve()), "--nodes", str(args.nodes), "--rounds", str(args.rounds),
                                "--seed", str(args.seed), "--interval-ms", str(args.interval_ms), "--binary", args.binary,
                                "--output", str(args.output.resolve()), *(["--trace"] if args.trace else []),
                                *(["--tmpfs-db"] if args.tmpfs_db else []), "--host-netns", os.readlink("/proc/self/ns/net")])
    finally:
        after = host_snapshot()
        (args.output / "host-after.json").write_text(json.dumps(after, indent=2))
        if stable_snapshot(before) != stable_snapshot(after):
            raise RuntimeError("Конфигурация сети хоста изменилась во время теста")


if __name__ == "__main__":
    sys.exit(main())
