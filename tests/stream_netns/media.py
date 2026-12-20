#!/usr/bin/env python3
"""Изолированный CHAT. Обычный utun, TCP headless на lo каждого узла и локальная консоль."""

import argparse
import csv
import hashlib
import json
import os
import random
import re
import select
import shutil
import signal
import socket
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager, ExitStack
from dataclasses import replace
from pathlib import Path
from threading import Event

from join_report import verify_members
from network import Network
from run import host_snapshot, stable_snapshot
from topology import COUNTRIES, NODES, Node

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
MIB = 1024**2
STEPS = (5, 10, 20, 30, 50, 75, 100, 150, 200, 300, 400, 500)
PROFILES = [(6000, 4000, 20, 0), (2000, 1000, 50, 0.1), (512, 128, 150, 1), (1000, 256, 100, 0.5), (256, 64, 250, 4)]


def topology(count):
    # Первые NAT оставляем с исходными номерами для диапазонов портов strict.
    nodes = list(NODES[: min(count, 16)]) if count >= 16 else []
    for i in range(len(nodes), count):
        region = COUNTRIES[i % 3]
        host = 20 + i // 3
        if host >= 101:
            host += 2
        nodes.append(
            Node(
                i + 1,
                region.name,
                region.gateway.rsplit(".", 1)[0] + f".{host}",
                region.gateway,
                None,
                2 if 16 <= i % 20 <= 18 else 1,
            )
        )
    return nodes


def balanced_join(nodes, supers):
    """Примерно треть клиентов входит напрямую. Остальные идут по кругу через публичных клиентов."""
    clients = nodes[1 + supers:]
    direct = [n.name for n in clients if not n.nat and n.client_type == 1][:(len(clients) + 2) // 3]
    if not direct:
        return {}
    leaves = [n.name for n in clients if n.name not in direct]
    return {name: direct[i % len(direct)] for i, name in enumerate(leaves)}


def received_lanes(window):
    """Позиции общие для блока. У нового подключения до первых DATA счётчик выдачи равен нулю."""
    if not window["received"]:
        return 0
    return window["mask"] & sum(1 << i for i, size in enumerate(window["lane_bytes"]) if size)


def first_relay(tree, owner, done):
    """Выбираем ретранслятор по пересечению полос двух уже начатых передач одного блока."""
    incoming = {}
    for (node, block, mask), peer in tree.items():
        if peer == owner and node not in done:
            incoming[node, block] = incoming.get((node, block), 0) | mask
    return min((peer for (node, block, mask), peer in tree.items()
                if node not in done and node != peer and incoming.get((peer, block), 0) & mask), default=None)


def available():
    return int(re.search(r"MemAvailable:\s+(\d+)", Path("/proc/meminfo").read_text())[1]) // 1024


def now():
    return time.clock_gettime_ns(time.CLOCK_BOOTTIME) // 1000


@contextmanager
def ingress_monitor(net, nodes, inflight=False):
    """Счётчик eth0 после входного TBF. Измеряем независимо от RPC, перезапуска и пауз utun."""
    with ExitStack() as stack:
        if inflight:
            import media_qdisc
            sample_queues = media_qdisc.setup(stack, net, nodes)
        devices = {}
        for node in nodes:
            net.prefix(node)  # Проверка владельца namespace перед открытием procfs.
            keeper, _ = net.namespaces[node]
            devices[node] = stack.enter_context(Path(f"/proc/{keeper.pid}/net/dev").open())
        log = stack.enter_context((net.directory / "ingress.csv").open("w"))
        log.write("t_us,node,rx_bytes\n")
        stop = Event()

        def sample():
            if inflight:
                sample_queues(now)
            for name, dev in devices.items():
                dev.seek(0)
                fields = next((line.split() for line in dev if line.lstrip().startswith("eth0:")), None)
                if not fields:
                    raise RuntimeError(f"{name}: нет eth0 в счётчиках namespace")
                log.write(f"{now()},{name},{int(fields[1])}\n")
            log.flush()

        def monitor():
            while not stop.wait(0.1):
                sample()

        sample()
        with ThreadPoolExecutor(max_workers=1) as pool:
            worker = pool.submit(monitor)
            try:
                yield
            finally:
                stop.set()
                worker.result()
                sample()


class DatabaseBusy(Exception):
    """Ядро явно отклонило задачу до постановки в очередь."""


class Client:
    def __init__(self, lab, node):
        self.lab, self.node, self.name = lab, node, node.name
        self.path = lab.net.directory / node.name
        self.path.mkdir()
        (self.path / "db").mkdir()
        key = json.loads(subprocess.check_output([HERE / "stream_lab_node", "--identity", f"media:{lab.args.seed}:{node.name}"]))
        self.ed = key["ed25519"]
        # sc_derive_node_id_from_pubkey использует первые 8 байт SHA256 в порядке байтов этой машины.
        digest = hashlib.sha256(bytes.fromhex(key["public"])).digest()
        self.transport_id = f"{int.from_bytes(digest[:8], sys.byteorder) & 0x7fffffffffffffff:016x}"
        self.cfg = self.path / "node.conf"
        self.cfg.write_text(f"""[global]
my_node_name={node.name}
my_private_key={key["private"]}
my_public_key={key["public"]}
client_type={node.client_type}
auto_sockets=no
db_path={self.path}/db
debug_level=warn
[ntp]
enabled=no
[allowed_keys]
allow_all=1
[chatserver]
headless_control_bind=127.0.0.1:9999
group_autoconnect={int(self.name not in lab.parents)}
storage_autoload=0
member_files_enabled=0
media_download_max_peers={lab.args.rx_peers}
join_policy=0
[debug]
etcp_dump={"trace" if lab.args.profile_uplink else "warn"}
traffic={"trace" if lab.args.capture else "warn"}
dump={"debug" if lab.args.capture and node.name in lab.args.transport_nodes else "warn"}
{"general=info" if lab.args.profile_routes else ""}
{"bgp=info" if lab.args.profile_routes else ""}
media={"debug" if lab.args.profile_media else "info"}
etcp={"debug" if node.name in lab.args.transport_nodes else "warn"}
etcp_route={"debug" if node.name in lab.args.transport_nodes else "warn"}
chat_sync=info
control=debug
db_changes={"debug" if lab.args.profile_joins else "info"}
[server:udp]
addr={node.ip}:{node.udp_port}
type={"nat" if node.nat else "public"}
transport=udp
""")
        if lab.args.clean:
            self.down = lab.args.clean_kbps
            self.up = lab.args.clean_up_kbps
            self.delay, self.loss = 0, 0
        else:
            profile = 3 if node.client_type == 2 else 0 if node.number <= 3 else lab.rng.choices([0, 1, 2, 4], [15, 45, 20, 5])[0]
            down, up, self.default_delay, self.default_loss = PROFILES[profile]
            self.delay = self.loss = None
            self.down = int(down * lab.args.rate)
            self.up = int(up * lab.args.rate)
        if self.name == "n01" and lab.args.author_up_kbps:
            self.up = lab.args.author_up_kbps
        self.log = self.path / "utun.log"
        self.sock = None
        self.pos = self.resume = 0
        self.start()

    def start(self):
        if self.sock:
            self.sock.close()
            # Новый процесс открывает -l с обнулением. Забираем последние события завершённого процесса.
            self.events()
            archive = self.log.rename(self.path / f"utun-before-restart-{now()}.log")
            self.lab.record(node=self.name, archived_log=archive.name)
            self.pos = 0
        planner = self.lab.args.planner
        is_super = 2 <= int(self.name[1:]) <= self.lab.args.supers+1
        silent = planner == "silent" and is_super
        with (self.path / "stderr").open("a") as err:
            self.proc = self.lab.net.spawn(
                self.name,
                [self.lab.args.binary, "-f", "-c", self.cfg, "-p", self.path / "pid", "-l", self.log],
                env=dict(os.environ, UTUN_MEDIA_PLANNER="0" if silent or planner == "off" else "1",
                         UTUN_MEDIA_PLAN_BLACKOUT="1" if planner == "recover" and is_super else "0",
                         UTUN_MEDIA_DROP_FIRST_GRANT="1" if planner == "reseed" and self.name == "n01" else "0"),
                stdout=subprocess.DEVNULL,
                stderr=err,
            )
        self.lab.net.prefix(self.name)
        pid = self.lab.net.namespaces[self.name][0].pid
        with open("/proc/self/ns/net") as home, open(f"/proc/{pid}/ns/net") as target:
            try:
                os.setns(target.fileno(), os.CLONE_NEWNET)
                deadline = time.monotonic() + self.lab.args.rpc_timeout
                while time.monotonic() < deadline:
                    if self.proc.poll() is not None:
                        raise RuntimeError(f"{self.name} exited, see {self.path}")
                    try:
                        self.sock = socket.create_connection(("127.0.0.1", 9999), timeout=self.lab.args.rpc_timeout)
                        break
                    except ConnectionRefusedError:
                        time.sleep(0.05)
                else:
                    raise RuntimeError(f"no control socket {self.name} after {self.lab.args.rpc_timeout}s, see {self.path}")
            finally:
                os.setns(home.fileno(), os.CLONE_NEWNET)
        self.rpc("ping")

    def rpc(self, cmd, **fields):
        deadline = time.monotonic() + self.lab.args.rpc_timeout
        while True:
            self.submit(cmd, **fields)
            try:
                return self.reply()
            except DatabaseBusy:
                if time.monotonic() >= deadline:
                    raise
                time.sleep(1)

    def submit(self, cmd, **fields):
        if getattr(self, "request", None):
            raise RuntimeError(f"{self.name} busy on {self.request[0]}")
        self.request = (cmd, now())
        self.sock.sendall(json.dumps(dict(id=1, cmd=cmd, **fields)).encode() + b"\n")

    def reply(self):
        cmd, started = self.request
        line = bytearray()
        while not line.endswith(b"\n"):
            try:
                data = self.sock.recv(32768)
            except TimeoutError as exc:
                raise RuntimeError(f"{self.name} timeout on {cmd}, see {self.log}") from exc
            if not data:
                raise RuntimeError(f"{self.name} disconnected on {cmd}")
            line.extend(data)
        self.request = None
        reply = json.loads(line)
        if not reply["ok"]:
            if reply["error"] == "database busy":
                self.lab.record(node=self.name, rejected=cmd)
                raise DatabaseBusy(self.name)
            raise RuntimeError(f"{self.name} {cmd}: {reply['error']}")
        elapsed = (now() - started) / 1000
        if elapsed > 500 or cmd in ("create_channel", "invite", "connect", "attach", "attachment_download", "member_role"):
            self.lab.record(node=self.name, rpc=cmd, ms=round(elapsed, 2))
        return reply["data"]

    def shape(self, up=None, down=None, delay=None, loss=None):
        net = self.lab.net
        # В чистом профиле оставляем место для одновременных всплесков от нескольких поставщиков.
        queue = ["limit", "96mb"] if self.lab.args.clean else ["latency", "180ms"]
        if up:
            net.command(
                self.name,
                ["tc", "qdisc", "replace", "dev", "eth0", "root", "tbf", "rate", f"{up}kbit", "burst", "8kb", *queue],
            )
        if down:
            net.command(
                self.node.nat or "r" + self.node.country,
                [
                    "tc",
                    "qdisc",
                    "replace",
                    "dev",
                    "p" + self.name,
                    "root",
                    "tbf",
                    "rate",
                    f"{down}kbit",
                    "burst",
                    "8kb",
                    *queue,
                ],
            )
        if delay is not None or loss is not None:
            if delay is not None:
                self.delay = delay
            if loss is not None:
                self.loss = loss
            for region in COUNTRIES:
                net.netem(self.node, region.name, rtt=self.delay, loss=self.loss)

    def restore(self):
        if self.lab.args.clean:
            self.shape(self.up, self.down)
        else:
            self.shape(self.up, self.down, self.default_delay, self.default_loss)

    def events(self):
        if self.log.stat().st_size < self.pos:
            self.pos = 0
        with self.log.open(errors="replace") as f:
            f.seek(self.pos)
            for line in f:
                if any(
                    key in line
                    for key in (
                        "BLOCK_REQ to ",
                        "TX started peer=",
                        "TX DONE peer=",
                        "download finished group=",
                        "swarm ",
                        "block verified block=",
                        "failover block=",
                        "RELAY_FULL block=",
                    )
                ):
                    self.lab.record(node=self.name, event=line.strip())
            self.pos = f.tell()


class Trial:
    def __init__(self, net, args):
        self.net, self.args = net, args
        self.parents = balanced_join(net.nodes, args.supers)
        self.rng = random.Random(args.seed)
        self.nodes, self.keys, self.tree, self.progress = {}, {}, {}, {}
        self.log = (net.directory / "events.jsonl").open("w", buffering=1)
        self.socket = socket.socket(socket.AF_UNIX)
        self.socket.bind(str(net.directory / "ctl"))
        self.socket.listen()
        self.stages = {}
        self.obj = None
        self.start_time = now()

    def stage(self, name, **details):
        elapsed = round((now() - self.start_time) / 1e6, 3)
        self.stages[name] = dict(elapsed_s=elapsed, **details)
        self.record(stage=name, **self.stages[name])
        print(f"{elapsed:.3f}s {name}", details, flush=True)
        (self.net.directory / "stages.json").write_text(json.dumps(self.stages, indent=2))

    def record(self, **fields):
        self.log.write(json.dumps(dict(t=now(), **fields)) + "\n")

    def command(self, line):
        self.record(command=line)
        op, *parts = line.split()
        if op == "tree":
            return [
                f"{src} -> {dst} block={b} mask={mask:02x}"
                for (dst, b, mask), src in self.tree.items()
                if not parts or b == int(parts[-1])
            ]
        if op == "stages":
            return self.stages
        if op == "status":
            return self.progress
        if op == "memory":
            return available()
        name = f"n{int(parts[0].lstrip('n')):02d}"
        c = self.nodes[name]
        if op in ("node", "download", "cancel") and not self.obj:
            raise RuntimeError("attachment not yet published")
        if op == "node":
            return c.rpc("attachment_status", **self.obj)
        if op in ("download", "cancel"):
            return c.rpc("attachment_" + op, **self.obj)
        if self.args.clean:
            raise ValueError("fixed network profile (--clean)")
        if op in ("offline", "online"):
            self.net.command(name, ["ip", "link", "set", "eth0", "down" if op == "offline" else "up"])
            self.record(node=name, scenario_state=op)
        elif op == "freeze":
            duration = float(parts[1])
            c.proc.send_signal(signal.SIGSTOP)
            self.record(node=name, scenario_state="freeze")
            c.resume = time.monotonic() + duration
        elif op in ("kill", "restart"):
            if c.request:
                raise RuntimeError(f"{name} has a pending RPC")
            c.proc.kill()
            self.record(node=name, scenario_state="kill")
            c.proc.wait()
            c.resume = 0
            if op == "restart":
                c.start()
                self.record(node=name, scenario_state="started")
        elif op == "restore":
            c.restore()
        elif op == "speed" and parts[1] in ("up", "down"):
            c.shape(**{parts[1]: int(parts[2].rstrip("k"))})
        elif op in ("delay", "loss"):
            c.shape(**{op: float(parts[1])})
        else:
            raise ValueError("unknown command")
        if self.args.profile_media and (op == "restore" or (op == "speed" and parts[1] == "up")):
            self.sample_upload(c, op)
        if self.args.profile_media and (op == "restore" or (op == "speed" and parts[1] == "down")):
            self.sample_ingress(c, op)
        print("applied", line, flush=True)
        return "ok"

    def tick(self, wake_at=None):
        for c in self.nodes.values():
            if c.resume and time.monotonic() >= c.resume:
                c.proc.send_signal(signal.SIGCONT)
                self.record(node=c.name, scenario_state="resume")
                c.resume = 0
            c.events()
        if select.select([self.socket], [], [], 0)[0]:
            with self.socket.accept()[0] as s:
                s.settimeout(1)
                try:
                    value = self.command(s.recv(512).decode())
                except (ValueError, KeyError, IndexError, OSError, RuntimeError, DatabaseBusy, subprocess.SubprocessError) as exc:
                    value = str(exc)
                s.sendall(json.dumps(value).encode())
        time.sleep(0.2 if wake_at is None else min(0.2, max(0, wake_at - time.monotonic())))

    def multi(self, clients, cmd, **fields):
        # Одна команда на сокет. Медленный SQL одного участника не задерживает отправку остальным.
        pending = {c.sock: c for c in clients}
        for c in pending.values():
            c.submit(cmd, **fields)
        deadline = time.monotonic() + self.args.rpc_timeout
        retries = {}
        while pending or retries:
            for c, due in list(retries.items()):
                if time.monotonic() >= due:
                    c.submit(cmd, **fields)
                    pending[c.sock] = c
                    del retries[c]
            ready = select.select(list(pending), [], [], 0.25)[0]
            for sock in ready:
                c = pending.pop(sock)
                try:
                    row = c.reply()
                except DatabaseBusy:
                    retries[c] = time.monotonic() + 1 + self.rng.random()
                    continue
                yield c, row
            if (pending or retries) and time.monotonic() >= deadline:
                raise RuntimeError(f"{cmd} timeout {[c.name for c in (*pending.values(), *retries)]}")
            if not ready:
                self.tick()

    def sample_upload(self, client, phase):
        # ip link не показывает потери внутри ограничителя скорости TBF.
        result = self.net.command(client.name, ["tc", "-j", "-s", "qdisc", "show", "dev", "eth0"])
        for q in json.loads(result.stdout):
            if q["kind"] == "tbf" and q.get("root"):
                self.record(node=client.name, upload=phase, handle=q["handle"], rate_Bps=q["options"]["rate"],
                            **{k: q[k] for k in ("bytes", "packets", "drops", "backlog", "qlen")})
                return
        print(f"WARNING: {client.name} no upload TBF at {phase}", flush=True)

    def sample_ingress(self, c, phase):
        gateway = c.node.nat or "r" + c.node.country
        result = self.net.command(gateway, ["tc", "-j", "-s", "qdisc", "show", "dev", "p" + c.name])
        q = next(q for q in json.loads(result.stdout) if q["kind"] == "tbf" and q.get("root"))
        rate = q["options"]["rate"]
        self.record(node=c.name, ingress=phase, rate_Bps=rate, drops=q["drops"], backlog=q["backlog"])
        return rate

    def change_ingress(self, c, kbps, phase):
        # Меняем действующий TBF на входе одного получателя, сохраняя очередь и счётчики потерь.
        gateway = c.node.nat or "r" + c.node.country
        self.net.command(gateway, ["tc", "qdisc", "change", "dev", "p" + c.name, "root", "tbf",
                                   "rate", f"{kbps}kbit", "burst", "8kb", "limit", "96mb"])
        if self.sample_ingress(c, phase) != kbps * 125:
            raise RuntimeError(f"{c.name} ingress did not change to {kbps} kbit/s")
        print(f"Branch {c.name} {phase} down {kbps} kbit/s", flush=True)

    def counters(self, phase):
        # Один снимок на границе этапа. Счётчики eth0 сохраняются при перезапуске процесса.
        for c in self.nodes.values():
            self.sample_upload(c, phase)
            if self.args.clean:
                self.sample_ingress(c, phase)
            result = self.net.command(c.name, ["ip", "-j", "-s", "link", "show", "dev", "eth0"])
            link = json.loads(result.stdout)[0]
            stats = link.get("stats64") or link["stats"]
            self.record(node=c.name, counters=phase, rx=stats["rx"]["bytes"], tx=stats["tx"]["bytes"],
                        down_kbps=c.down, up_kbps=c.up,
                        rtt_ms=c.delay, loss_pct=c.loss)

    def run(self):
        for n in self.net.nodes:
            client = Client(self, n)
            self.nodes[n.name] = client
            self.keys[client.ed] = n.name
        owner, *others = self.nodes.values()
        self.record(identities=self.keys, supers=self.args.supers, profile_uplink=self.args.profile_uplink,
                    profile_inflight=self.args.profile_inflight, clean=self.args.clean,
                    transport_ids={c.transport_id: c.name for c in self.nodes.values()} if self.args.profile_uplink else {},
                    local_ips={n.name: n.ip for n in self.net.nodes} if self.args.profile_uplink else {},
                    unique_lan_ports=self.args.unique_lan_ports,
                    clean_kbps=self.args.clean_kbps, clean_up_kbps=self.args.clean_up_kbps,
                    search_width=self.args.search_width, suggestions=self.args.suggestions, rx_peers=self.args.rx_peers,
                    planner=self.args.planner, coordinator=self.args.coordinator, slow_first_kbps=self.args.slow_first_kbps,
                    tx_mode=self.args.tx_mode, tx_period_ms=self.args.tx_period_ms,
                    tx_percent=self.args.tx_percent, tx_slots=self.args.tx_slots, author_up_kbps=self.args.author_up_kbps)
        self.stage("nodes_ready", nodes=len(self.nodes), supers=self.args.supers, via_clients=len(self.parents))
        anchor = others[0] if self.args.supers else owner
        ch = owner.rpc("create_channel", name="media-lab")["channel_id"]
        link = owner.rpc("invite", ch=ch)["link"]
        self.stage("channel_created", channel=ch)
        links = {owner.name: link}
        joining = now()
        joined, converged, retries = set(), set(), 0
        # Автор хранит только четыре последних приглашения. Используем ссылку всей ветвью сразу.
        for i, c in enumerate(sorted(others, key=lambda node: self.parents.get(node.name, ""))):
            parent = self.parents.get(c.name, owner.name)
            if parent not in links:
                # Ссылку выдаёт автор, а точкой входа служит уже подключённый клиент.
                relay = self.nodes[parent]
                until = time.monotonic() + 30
                while f"] {parent} ETCP:UP" not in anchor.rpc("status"):
                    if time.monotonic() > until:
                        raise RuntimeError(f"{parent} did not connect to {anchor.name}")
                    self.tick()
                links[parent] = owner.rpc("invite", ch=ch, ed25519=relay.ed)["link"]
            self.record(node=c.name, join_via=parent)
            c.rpc("connect", link=links[parent])
            if i < self.args.supers:
                until = time.monotonic() + 30
                # Клиент может увидеть канал до того, как владелец сохранит участника.
                while not (
                    any(row["id"] == ch for row in c.rpc("channels"))
                    and any(row["node_id"] == c.ed for row in owner.rpc("members", ch=ch))
                ):
                    if time.monotonic() > until:
                        raise RuntimeError(f"{c.name} supernode JOIN timeout")
                    self.tick()
                owner.rpc("member_role", ch=ch, ed25519=c.ed, supernode=1)
            if i % 5 == 4 and i + 1 < len(others):
                for _ in range(round(5 * self.args.join_pause)):
                    self.tick()
        self.stage("joins_submitted", count=len(others))
        deadline = time.monotonic() + max(120, len(others) * 4)
        last = None
        retry = time.monotonic() + 12
        while True:
            pending = []
            again = time.monotonic() >= retry
            query = [c for c in self.nodes.values() if c.name not in converged]
            for c, channels in self.multi(query, "channels"):
                members = next((row["peers"] for row in channels if row["id"] == ch), None)
                if members is not None and c.name not in joined:
                    self.record(node=c.name, joined_s=(now() - joining) / 1e6, peers=members)
                    joined.add(c.name)
                    if len(joined) == len(self.nodes):
                        self.stage("all_joined", retries=retries)
                if members is None and again:
                    retries += 1
                    print(f"JOIN retry {c.name}", flush=True)
                    parent = self.nodes[self.parents.get(c.name, owner.name)]
                    retry_link = owner.rpc("invite", ch=ch, ed25519=parent.ed)["link"] if self.parents else link
                    c.rpc("connect", link=retry_link)
                if not members or members < len(self.nodes):
                    pending.append(c.name)
                else:
                    self.record(node=c.name, converged_s=(now() - joining) / 1e6, peers=members)
                    converged.add(c.name)
            if again:
                retry = time.monotonic() + 15
            if not pending:
                break
            self.tick()
            if len(pending) != last:
                print(f"JOIN pending {len(pending)} {pending[:8]}", flush=True)
                last = len(pending)
            if time.monotonic() > deadline:
                raise RuntimeError(f"JOIN incomplete {pending}")
            time.sleep(0.5)
        self.stage("membership_synced", members=len(converged), retries=retries)
        if self.args.join_only:
            return {name: row for name, row in self.stages.items() if name in ("all_joined", "membership_synced")}
        path = self.net.directory / "sample.bin"
        path.write_bytes(self.rng.randbytes(self.args.kib * 1024))
        digest = hashlib.sha256(path.read_bytes()).digest()
        published = now()
        owner.rpc("attach", ch=ch, path=str(path))
        deadline = time.monotonic() + max(90, len(others))
        pending = list(others)
        message = None
        while pending:
            if not message:
                rows = owner.rpc("messages", ch=ch, count=1)
                if rows:
                    message = rows[0]["message_id"]
                    self.stage("published", message=message, kib=self.args.kib)
            if message:
                for c, messages in self.multi(pending, "messages", ch=ch, count=1):
                    if any(row["message_id"] == message for row in messages):
                        self.record(node=c.name, synced_s=(now() - published) / 1e6)
                        pending.remove(c)
            if pending and time.monotonic() > deadline:
                raise RuntimeError(f"CHAT sync timeout {[c.name for c in pending]}")
            if pending:
                self.tick()
        self.stage("message_synced", recipients=len(others))
        if self.args.clean:
            # Даём завершиться фоновым обменам после JOIN до установки ограничителей.
            self.stage("settling", seconds=10)
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline:
                self.tick()
        self.obj = {"ch": ch, "message_id": message}
        # Выбор делает сам автор до первой загрузки. Остальные суперузлы
        # участвуют в передаче наравне с обычными получателями.
        if self.args.planner != "off" and self.args.supers and self.args.kib > 4 and self.args.rx_peers > 1:
            candidate = owner.rpc("attachment_status", **self.obj)["planner_candidate"]
            leader = self.keys.get(candidate)
            if not leader or leader not in {c.name for c in others[:self.args.supers]}:
                raise RuntimeError(f"author did not select a reachable coordinator, candidate={candidate!r}")
            others = [c for c in others if c.name != leader]
            self.stage("distribution_roles", author=owner.name, manager=leader, receivers=[c.name for c in others])
        for c in self.nodes.values():
            c.restore()
        if self.args.background_seconds:
            # Те же участники, профили и опубликованный файл, загрузку ещё не запрашивали.
            self.counters("background")
            self.stage("background_started", seconds=self.args.background_seconds)
            deadline = time.monotonic() + self.args.background_seconds
            while time.monotonic() < deadline:
                self.tick()
        captures = []
        try:
            if self.args.capture:
                # eth0 отправителя видит пакет до входного TBF адресата, eth0 адресата — после.
                for c in self.nodes.values():
                    with (c.path / "traffic.pcap").open("wb") as out:
                        proc = self.net.spawn(c.name, ["tcpdump", "-Z", "root", "-p", "-n", "-U", "-B", "8192",
                                                      "-i", "eth0", "-w", "-"], stdout=out, stderr=subprocess.PIPE,
                                              env=dict(os.environ, LC_ALL="C"))
                    captures.append((c.name, proc))
                for name, proc in captures:
                    if not select.select([proc.stderr], [], [], 5)[0]:
                        raise RuntimeError(f"{name} tcpdump startup timeout")
                    line = proc.stderr.readline().decode().strip()
                    if "listening on eth0" not in line:
                        raise RuntimeError(f"{name} tcpdump: {line}")
                print(f"Capture active on {len(captures)} nodes", flush=True)
            if self.args.profile_media:
                self.counters("before")
                with ingress_monitor(self.net, self.nodes, self.args.profile_inflight):
                    return self.download(owner, others, digest)
            return self.download(owner, others, digest)
        finally:
            if captures:
                time.sleep(0.2)  # Даём libpcap выгрузить последнюю порцию пакетов.
                for _, proc in captures:
                    proc.send_signal(signal.SIGINT)
                for name, proc in captures:
                    stats = proc.communicate(timeout=5)[1].decode().strip()
                    self.record(node=name, tcpdump=stats, rc=proc.returncode)
                    if proc.returncode or "0 packets dropped by kernel" not in stats.splitlines():
                        print(f"WARNING: {name} tcpdump rc={proc.returncode} {stats}", flush=True)

    def download(self, owner, others, digest):
        # У стенда отдельный процесс. Общий дедлайн прерывает и ожидание RPC, включая самый первый запрос.
        class DownloadDeadline(Exception):
            pass

        def expire(signum, frame):
            raise DownloadDeadline

        done, last_progress = {}, {}
        previous = signal.signal(signal.SIGALRM, expire)
        started = time.monotonic()
        self.slow_first = None
        try:
            signal.setitimer(signal.ITIMER_REAL, self.args.timeout)
            if self.args.capture:
                self.record(capture_start_ns=time.time_ns(), start_tb=now())
            self.collect_downloads(owner, others, digest, started, done, last_progress)
        except DownloadDeadline:
            pass
        finally:
            signal.setitimer(signal.ITIMER_REAL, 0)
            signal.signal(signal.SIGALRM, previous)
            if self.slow_first:
                self.change_ingress(self.slow_first, self.slow_first.down, "restored")
        if self.args.slow_first_kbps and self.slow_first is None:
            raise RuntimeError("no first relay with downstream requests to throttle")
        if len(done) == len(others):
            self.stage("all_verified", recipients=len(done), download_s=max(done.values()))
            return done
        # RPC может ждать очереди БД. Показываем последний наблюдавшийся прогресс, включая ожидание источника.
        pending = {}
        end = time.monotonic()
        for c in others:
            if c.name in done:
                continue
            row = self.progress.get(c.name, {})
            pending[c.name] = {key: row.get(key) for key in ("bytes", "size", "waiting", "peers", "indexed")}
            pending[c.name]["unchanged_s"] = round(end - last_progress[c.name], 3) if c.name in last_progress else None
        self.stage("download_timeout", verified=len(done), download_s=round(end - started, 3), pending=pending)
        raise RuntimeError(f"timeout: {sorted(pending)}")

    def collect_downloads(self, owner, others, digest, started, done, last_progress):
        print("download", self.obj, "nodes", len(others), flush=True)
        for c, _ in self.multi(others, "attachment_download", **self.obj):
            self.record(node=c.name, download_requested_s=time.monotonic() - started)
        self.stage("downloads_submitted", recipients=len(others))
        fault, restarted, last_sample = None, None, {}
        # Последний опрос оставляет 100 мс на ответы и SHA-256. Общий SIGALRM по-прежнему жёсткий.
        final_poll = started + self.args.timeout - 0.1
        sample_at = min(started + 1, final_poll)
        while True:
            self.tick(sample_at)
            sampled = time.monotonic()
            if sampled < sample_at:
                continue
            elapsed = sampled - started
            sample_at = min(sampled + 1, final_poll) if sampled < final_poll else sampled + 1
            active = [c for c in others if c.name not in done and not c.resume and c.proc.poll() is None]
            self.tree.clear()
            transferring = {}
            for c, row in self.multi(active, "attachment_status", **self.obj):
                if self.progress.get(c.name, {}).get("bytes") != row["bytes"]:
                    last_progress[c.name] = time.monotonic()
                if self.args.profile_media and time.monotonic() - max(last_progress[c.name], last_sample.get(c.name, 0)) >= 5:
                    self.sample_upload(c, "stalled")
                    last_sample[c.name] = time.monotonic()
                self.progress[c.name] = row
                for r in row["ranges"]:
                    peer = self.keys.get(r["peer"], r["peer"][:10])
                    self.tree[c.name, r["block"], r["mask"]] = peer
                    if self.args.slow_first_kbps and self.slow_first is None:
                        mask = received_lanes(r)
                        if mask:
                            transferring[c.name, r["block"], mask] = peer
                if self.args.restart and not restarted and 0 < row["bytes"] < row["size"] and c.name != fault:
                    restarted = c.name
                    self.stage("process_restart", node=restarted, saved=row["bytes"])
                    self.command(f"restart {restarted}")
                    continue
                if row["indexed"]:
                    copies = [
                        p
                        for p in (c.path / "db").rglob("*")
                        if p.is_file() and ".blocks-v1" not in p.parts and p.stat().st_size == self.args.kib * 1024
                    ]
                    if not any(hashlib.sha256(p.read_bytes()).digest() == digest for p in copies):
                        raise RuntimeError(f"{c.name} bad content")
                    done[c.name] = round(time.monotonic() - started, 3)
                    self.record(node=c.name, verified_s=done[c.name])
            self.record(progress=self.progress)
            print(
                f"{elapsed:.1f}s OK {len(done)}/{len(others)} sources {len(self.tree)} RAM available {available()} MiB",
                flush=True,
            )
            if self.args.slow_first_kbps:
                if self.slow_first is None:
                    first = first_relay(transferring, owner.name, done)
                    if first:
                        print(f"Branch {first} selected after DATA on both legs, active ranges {len(transferring)}", flush=True)
                        self.slow_first = self.nodes[first]
                        self.change_ingress(self.slow_first, self.args.slow_first_kbps, "throttled")
                        restore_at = time.monotonic() + 12
                elif self.slow_first and time.monotonic() >= restore_at:
                    self.change_ingress(self.slow_first, self.slow_first.down, "restored")
                    self.slow_first = False
            if self.args.faults and not fault:
                sources = [src for src in self.tree.values() if src in self.nodes and src != owner.name]
                if self.args.fault_node or sources:
                    fault = self.args.fault_node or max(sorted(sources), key=sources.count)
                    self.command(f"speed {fault} up 96")
                    self.command(f"loss {fault} 4")
                    self.command(f"freeze {fault} 5")
            if fault and elapsed > 12 and fault != "done":
                self.command(f"restore {fault}")
                fault = "done"
            if len(done) == len(others):
                if self.args.faults and not fault:
                    raise RuntimeError("no active relay to disrupt")
                if self.args.restart and not restarted:
                    raise RuntimeError("no incomplete download to restart")
                return


def inside(args):
    nodes = topology(args.nodes)
    if args.unique_lan_ports:
        # Отдельный контроль. Сохраняем адреса и внешние отображения NAT, разводим внутренние пары IP и порта.
        nodes = [replace(n, udp_port=n.udp_port + n.number) if n.nat else n for n in nodes]
    net = Network(args.output, args.seed, args.host, nodes, clean=args.clean)
    try:
        net.build()
        trial = Trial(net, args)
        try:
            done = trial.run()
        finally:
            if args.profile_media and ("downloads_submitted" in trial.stages or "download_timeout" in trial.stages):
                trial.counters("after")
    finally:
        net.close()
    verify_members(net.directory, len(net.nodes), trial.stages["channel_created"]["channel"], trial.keys)
    (net.directory / "done.json").write_text(json.dumps(done, indent=2))


def stats(cg):
    fields = {}
    for key in ("memory.stat", "cpu.stat", "memory.events"):
        fields.update({a: int(b) for a, b in (s.split() for s in (cg / key).read_text().splitlines())})
    for key in ("memory.current", "memory.peak", "memory.swap.current"):
        fields[key] = int((cg / key).read_text())
    fields["pressure"] = (cg / "memory.pressure").read_text().splitlines()
    fields["available_mib"] = available()
    return fields


def launch(args, size):
    out = Path(args.output) / str(size)
    out.mkdir(mode=0o700, parents=True)
    budget = min(args.ram, available() - 4096)
    if budget < 256 or shutil.disk_usage(out).free < size * (args.kib * 2048 + 16 * MIB) + 1024 * MIB:
        raise RuntimeError("insufficient RAM/disk")
    # Обёртка живёт снаружи scope и может остановить опыт даже при зависании всех узлов.
    unit = f"utun-media-{os.getpid()}-{size}.scope"
    cmd = [
        "systemd-run",
        "--user",
        "--scope",
        "--unit=" + unit,
        "-p",
        f"MemoryMax={budget}M",
        "-p",
        "MemorySwapMax=0",
        "-p",
        f"CPUQuota={args.cores * 100}%",
        "unshare",
        "--user",
        "--map-root-user",
        "--keep-caps",
        "--mount",
        "--net",
        "--pid",
        "--fork",
        "--mount-proc",
        "--propagation",
        "private",
        "--kill-child",
        "--",
        sys.executable,
        str(Path(__file__).resolve()),
        *sys.argv[1:],
        "--nodes",
        str(size),
        "--output",
        str(out),
        "--host",
        os.readlink("/proc/self/ns/net"),
    ]
    before = stable_snapshot(host_snapshot())
    print("Trial", size, out, "budget", budget, "MiB", flush=True)
    child = subprocess.Popen(cmd)
    peak = 0
    try:
        with (out / "resources.jsonl").open("w", buffering=1) as log:
            while child.poll() is None:
                name = subprocess.check_output(
                    ["systemctl", "--user", "show", unit, "--value", "-p", "ControlGroup"], text=True
                ).strip()
                if name.endswith("/" + unit):
                    cg = Path("/sys/fs/cgroup") / name.lstrip("/")
                    try:
                        row = stats(cg)
                        if int(time.monotonic()) % 5 == 0:
                            row["pss_kib"] = {
                                pid: int(re.search(r"Pss:\s+(\d+)", Path("/proc", pid, "smaps_rollup").read_text())[1])
                                for pid in (cg / "cgroup.procs").read_text().split()
                            }
                        log.write(json.dumps(dict(t=now(), **row)) + "\n")
                        peak = max(peak, row["memory.peak"] / MIB)
                        if row["memory.current"] > budget * MIB * 0.9 or available() < 4096:
                            raise RuntimeError("RAM limit reached")
                    except (ProcessLookupError, FileNotFoundError):
                        pass
                time.sleep(1)
        stages = out / "stages.json"
        if args.profile_media and stages.exists() and {"downloads_submitted", "download_timeout"}.intersection(json.loads(stages.read_text())):
            subprocess.run([sys.executable, HERE / "media_report.py", out], check=True)
            report = json.loads((out / "media-report.json").read_text())
            modes = report["planner"]["modes"]
            if modes["violations"]:
                raise RuntimeError(f"mixed planner and local requests, see {out / 'plan_modes.csv'}")
            if args.planner == "recover" and not (modes["local_requests"] and modes["resumed"]):
                raise RuntimeError(f"did not exercise local search and return to coordinator, see {out / 'plan_modes.csv'}")
            if args.planner == "reseed":
                lost, recovered, planned = 0, 0, set()
                with (out / "search.csv").open() as source:
                    for row in csv.DictReader(source):
                        if row["event"] == "plan_drop_grant":
                            lost |= int(row["mask"])
                        if row["event"] == "assigned" and row.get("planned") == "1":
                            planned.add(row["id"])
                with (out / "chunks.csv").open() as source:
                    for row in csv.DictReader(source):
                        if row["block"] == "0" and row["holder"] == "n01" and row["id"] in planned and int(row["new_bytes"]):
                            recovered |= 1 << int(row["lane"])
                print(f"MEDIA reseed lost={lost:#04x} recovered_by_plan={recovered:#04x}")
                if lost != 0x33 or recovered & lost != lost:
                    raise RuntimeError(f"missing first grants or coordinated recovery, see {out / 'search.csv'}")
            if args.clean and report["clean"]["shaper_drops"]:
                raise RuntimeError(f"packet drops in clean profile, see {out / 'nodes.csv'}")
        if child.returncode or not (out / "done.json").exists():
            raise RuntimeError(f"trial failed, see {out}")
    finally:
        if child.poll() is None:
            subprocess.run(["systemctl", "--user", "stop", unit], check=True)
            child.wait()
        if before != stable_snapshot(host_snapshot()):
            raise RuntimeError("host network changed during trial")
    print(f"Peak {peak:.1f} MiB", flush=True)
    return peak


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", type=Path)
    parser.add_argument("--nodes", type=int, default=5)
    parser.add_argument("--supers", type=int, choices=(0, 1, 2), default=2, help="Число суперузлов помимо автора (по умолчанию 2)")
    parser.add_argument("--seed", type=int, default=31)
    parser.add_argument("--kib", type=int, default=2048)
    parser.add_argument("--clean", action="store_true", help="По умолчанию 1 Мбит/с в каждую сторону, без задержки, джиттера, потерь и сбоев")
    parser.add_argument("--slow-first-kbps", type=int, default=0, help="В --clean ограничить вход ретранслятора первой ветви на 12 с")
    parser.add_argument("--clean-kbps", type=int, help="Симметричная скорость каждого узла в --clean, кбит/с")
    parser.add_argument("--clean-up-kbps", type=int, help="Скорость отдачи всех узлов в --clean, заменяет исходящую скорость --clean-kbps")
    parser.add_argument("--rate", type=float, default=1)
    parser.add_argument("--ram", type=int, default=6144)
    parser.add_argument("--cores", type=int, default=8)
    parser.add_argument("--rpc-timeout", type=int, default=45)
    parser.add_argument("--join-pause", type=float, default=3)
    parser.add_argument("--timeout", type=int, default=30, help="Срок загрузки и проверки файла в секундах (по умолчанию 30)")
    parser.add_argument("--author-up-kbps", type=int, default=0, help="Отдача только автора после JOIN, кбит/с. В том числе в --clean. 0 — штатный профиль")
    parser.add_argument("--search-width", type=int, choices=[1, 3, 6], default=6)
    parser.add_argument("--planner", choices=["auto", "off", "silent", "recover", "reseed"], default="off",
                        help="auto — выбор автора, off — самостоятельный поиск по умолчанию, silent — молчание координаторов, "
                             "recover — потеря ответов PLAN в первые 4 секунды, reseed — потеря первых GRANTED автора по маске 0x33")
    parser.add_argument("--coordinator", choices=["off", "super", "author"], default="off",
                        help="Адресная помощь при простое полосы, по умолчанию локальный поиск")
    parser.add_argument("--suggestions", type=int, choices=[2, 3, 4], default=2)
    parser.add_argument("--rx-peers", type=int, choices=range(1, 17), default=4, help="Лимит поставщиков файла")
    parser.add_argument("--tx-mode", choices=["probe", "fixed", "direct"], default="probe", help="Проба, постоянный лимит или сокращение сразу")
    parser.add_argument("--tx-period-ms", type=int, choices=[250, 500, 1000], default=500)
    parser.add_argument("--tx-percent", type=int, default=80)
    parser.add_argument("--tx-slots", type=int, default=6)
    parser.add_argument("--profile-uplink", action="store_true", help="Разделить службы и типы UDP-пакетов через media_uplink_node")
    parser.add_argument("--profile-inflight", action="store_true", help="Проверять допуск DATA в окна роутера, соединения и линка ETCP")
    parser.add_argument("--unique-lan-ports", action="store_true", help="Развести внутренние UDP-порты узлов за разными NAT")
    parser.add_argument("--profile-routes", action="store_true", help="Включить --profile-media и трассировку CHECK/READY через посредников")
    parser.add_argument("--profile-media", action="store_true", help="Связать попытки выдачи и приёма, измерить трафик eth0")
    parser.add_argument("--capture", action="store_true", help="Снять PCAP на eth0 каждого участника через tcpdump")
    parser.add_argument("--background-seconds", type=int, default=0, help="Длительность контрольного замера до загрузки файла")
    parser.add_argument("--transport-nodes", nargs="+", default=[], help="Узлы с etcp и etcp_route на уровне debug, например n01 n08")
    parser.add_argument("--profile-joins", action="store_true", help="Сводка работы очереди SQLite каждые 5 с")
    parser.add_argument("--join-only", action="store_true", help="Завершить после синхронизации участников")
    parser.add_argument("--scale", action="store_true")
    parser.add_argument("--faults", action="store_true")
    parser.add_argument("--fault-node", help="Фиксированный узел для --faults вместо самого востребованного ретранслятора")
    parser.add_argument("--restart", action="store_true")
    parser.add_argument("--ctl", nargs="+")
    parser.add_argument("--host", help=argparse.SUPPRESS)
    parser.add_argument("--output", default=str(HERE / "runs" / ("media-" + time.strftime("%Y%m%d-%H%M%S"))))
    args = parser.parse_args()
    if args.profile_inflight:
        args.profile_uplink = True
        os.environ["UTUN_MEDIA_INFLIGHT_LAB"] = "1"
    if args.binary is None:
        args.binary = HERE / "media_uplink_node" if args.profile_uplink else ROOT / "src/utun"
    args.binary = args.binary.resolve()
    if args.profile_uplink and not args.binary.is_file():
        parser.error("build the uplink observer with make -C tests stream_netns/media_uplink_node")
    if args.capture and not shutil.which("tcpdump"):
        parser.error("--capture requires tcpdump")
    if args.capture or args.profile_uplink or (args.clean and not args.join_only):
        args.profile_media = True
    if args.profile_routes:
        args.profile_media = True
        os.environ["UTUN_MEDIA_ROUTE_LAB"] = "1"
    if args.ctl:
        with socket.socket(socket.AF_UNIX) as s:
            s.connect(str(Path(args.output) / "ctl"))
            s.sendall(" ".join(args.ctl).encode())
            print(s.makefile().read())
        return
    if not (3 <= args.nodes <= 500 and 0 < args.kib <= 51200 and 0.05 <= args.rate <= 10):
        parser.error("invalid size or rate")
    if args.planner in ("recover", "reseed") and (not args.profile_uplink or args.supers < 1 or args.join_only or args.kib <= 4 or args.rx_peers == 1):
        parser.error(f"--planner {args.planner} requires --profile-uplink, a supernode and a striped download with multiple peers")
    if args.planner == "reseed" and args.kib < 32:
        parser.error("--planner reseed requires at least 32 KiB")
    if args.clean_kbps is not None and (not args.clean or args.clean_kbps <= 0):
        parser.error("--clean-kbps requires --clean and a positive rate")
    if args.clean_up_kbps is not None and (not args.clean or args.clean_up_kbps <= 0):
        parser.error("--clean-up-kbps requires --clean and a positive rate")
    if args.clean_kbps is None:
        args.clean_kbps = 1000
    if args.clean_up_kbps is None:
        args.clean_up_kbps = args.clean_kbps
    if args.slow_first_kbps and (not args.clean or not 0 < args.slow_first_kbps < args.clean_kbps or args.join_only):
        parser.error("--slow-first-kbps requires a --clean download and a positive rate below --clean-kbps")
    if args.clean and (args.faults or args.restart or args.rate != 1):
        parser.error("--clean requires --rate 1 and no faults or restarts")
    if args.background_seconds < 0 or (args.background_seconds and not args.profile_media):
        parser.error("--background-seconds requires --profile-media and a nonnegative interval")
    if args.profile_media and args.join_only:
        parser.error("--profile-media requires a download")
    if not args.host and set(args.transport_nodes) - {n.name for n in topology(args.nodes)}:
        parser.error("unknown node in --transport-nodes")
    if args.cores < 1 or args.join_pause < 0 or args.rpc_timeout < 1 or args.timeout < 1:
        parser.error("invalid CPU, pause or timeout")
    if args.join_only and (args.faults or args.restart):
        parser.error("--faults and --restart require a download")
    if args.fault_node and (not args.faults or args.fault_node not in {n.name for n in topology(args.nodes)}):
        parser.error("--fault-node requires --faults and a node present in the test")
    if args.author_up_kbps < 0:
        parser.error("--author-up-kbps requires a nonnegative rate")
    if not 1 <= args.tx_slots <= 15 or not 1 <= args.tx_percent <= 100:
        parser.error("invalid TX slot limit or percentage")
    if args.host:
        os.environ["UTUN_MEDIA_COORDINATOR_LAB"] = args.coordinator
        os.environ["UTUN_MEDIA_SEARCH_LAB"] = f"{args.search_width},{args.suggestions}"
        mode = ["probe", "fixed", "direct"].index(args.tx_mode)
        os.environ["UTUN_MEDIA_TX_LAB"] = f"{mode},{args.tx_period_ms},{args.tx_percent},{args.tx_slots}"
        inside(args)
        return
    args.output = str(Path(args.output).resolve())
    sizes = [size for size in STEPS if args.scale and size < args.nodes] + [args.nodes]
    previous = peak = 0
    for size in sizes:
        if previous and peak * size / previous >= min(args.ram, available() - 4096) * 0.8:
            print(f"No headroom for {size} nodes based on peak at {previous}")
            break
        peak = launch(args, size)
        previous = size


if __name__ == "__main__":
    main()
