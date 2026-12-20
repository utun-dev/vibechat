#!/usr/bin/env python3
"""Разбор --profile-media после остановки клиентов. Одна строка attempts.csv на UUID запроса."""

import argparse
import csv
import hashlib
import json
from bisect import bisect_left
from statistics import median
from collections import Counter, defaultdict, deque
from itertools import groupby
from pathlib import Path


def write_csv(path, rows):
    with path.open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(dict.fromkeys(k for row in rows for k in row)))
        writer.writeheader()
        writer.writerows(rows)


def attributes(text):
    return dict(item.split("=", 1) for item in text.split())


class Uplink:
    """Раздельные срезы перед ETCP и перед UDP. Счётчики TBF относятся только к выходу интерфейса."""

    def __init__(self, uploads, transport_ids=None, local_ips=None):
        self.peers = transport_ids or {}
        self.local_ips = local_ips or {}
        self.bounds = defaultdict(dict)
        self.shapers = defaultdict(set)
        for u in uploads:
            if u["upload"] == "before":
                self.shapers[u["node"]].clear()
            self.shapers[u["node"]].add((u["handle"], u["rate_Bps"]))
            if u["upload"] in ("before", "after"):
                self.bounds[u["node"]][u["upload"]] = u
        self.rows = defaultdict(Counter)
        self.totals = defaultdict(Counter)
        self.paths = {}
        self.epochs = {}
        self.previous_probes = {}

    def path(self, node, event):
        """История за весь запуск. Для каждой эпохи сохраняем привязку к поколению линка, включая закрытые."""
        key = node, event["conn"], event["link"]
        when, action = int(event["t"]), event["event"]
        if action == "new":
            self.paths[key] = dict(node=node, peer=self.peers.get(event["peer"], event["peer"]), conn=event["conn"],
                                   link=event["link"], link_id=event["id"], sock=event["sock"], dst=event["dst"],
                                   server=int(event["server"]), start_us=when, attached=True, packets=0, init_bytes=0,
                                   detached_init=0, detached_bytes=0, after_close=0, local_init_bytes=0, repeat_init_bytes=0)
            if not int(event["server"]):
                pair = node, event["peer"], event["sock"], event["dst"]
                old = self.previous_probes.get(pair)
                current = self.paths[key]
                if old:
                    current.update(previous_conn=old["conn"], previous_link=old["link"], previous_reason=old.get("reason", "open"),
                                   start_gap_ms=(when - old["start_us"]) / 1000)
                self.previous_probes[pair] = current
        row = self.paths.get(key)
        if row is None:
            self.totals[node]["ncd_missing_events"] += 1
            return
        self.epochs[node, event["peer"], event["epoch"], event["link"], event["id"]] = row
        if action == "up":
            row.setdefault("up_us", when)
        elif action in ("attach", "detach"):
            row["attached"] = action == "attach"
            row[action + "_us"] = when
        elif action == "close":
            row["close_us"] = when
            row.setdefault("reason", "closed")
        elif action not in ("new", "down"):
            row["reason"] = action

    def add(self, node, event):
        stamp = int(event["t"])
        span = self.bounds[node]
        if "before" not in span or "after" not in span or not span["before"]["t"] <= stamp < span["after"]["t"]:
            return
        second = (stamp - span["before"]["t"]) // 1000000
        layer, kind, size = event["layer"], event["kind"], int(event["bytes"])
        peer = event.get("peer", "")
        neighbor = self.peers.get(peer, peer) if peer != "0000000000000000" else ""
        dst = event.get("dst", "")
        # У разных NAT совпадают частные адреса. Датаграмма на собственный IP не проходит через TBF eth0.
        if dst and dst.rpartition(":")[0] == self.local_ips.get(node):
            layer = "local"
        depth = event.get("depth", "")
        key = (node, second, layer, kind, event.get("id", ""), event.get("svc", ""), neighbor, event.get("link", ""), dst, depth)
        self.rows[key]["packets"] += 1
        self.rows[key]["bytes"] += size
        self.totals[node][layer + "_bytes"] += size
        self.totals[node][layer + "_packets"] += 1
        if layer == "udp":
            self.totals[node][kind + "_bytes"] += size
        if layer == "service" and depth and int(depth):
            # В visited первый адрес принадлежит отправителю. Даже у ACK
            # и рукопожатия видим, какой узел фактически переслал пакет.
            side = "origin" if int(depth) == 1 else "transit"
            self.totals[node][side + "_route_bytes"] += size
            service = {"7": "media", "17": "cm"}.get(event["svc"])
            if service:
                self.totals[node][side + "_" + service + "_bytes"] += size
        if kind == "init":
            stats = self.totals[node]
            row = self.epochs.get((node, peer, event.get("epoch"), event.get("link"), event.get("link_id")))
            if not row:
                stats["ncd_unmatched_init"] += 1
                return
            if row["packets"]:
                row["repeat_init_bytes"] += size
            else:
                row["first_init_us"] = stamp
            if layer == "local":
                row["local_init_bytes"] += size
            row["last_init_us"] = stamp
            row["packets"] += 1
            row["init_bytes"] += size
            if "close_us" in row:
                row["after_close"] += 1
                stats["ncd_after_close"] += 1
            elif not row["attached"] and "up_us" not in row and not row["server"]:
                row["detached_init"] += 1
                row["detached_bytes"] += size
                stats["ncd_detached_init"] += 1
                stats["ncd_detached_bytes"] += size

    def conflict(self, node):
        # У NCD здесь только настенное время. Отдельно считаем весь запуск, включая JOIN до начала скачивания.
        self.totals[node]["ncd_conflicts_run"] += 1

    def write(self, directory, nodes):
        rows = [dict(node=n, second=s, layer=layer, kind=kind, id=cmd, svc=svc, peer=peer, link=link, dst=dst, depth=depth, **counts)
                for (n, s, layer, kind, cmd, svc, peer, link, dst, depth), counts in sorted(self.rows.items())]
        summary = []
        for name in nodes:
            stats = self.totals[name]
            if not stats["udp_packets"]:
                raise ValueError(f"{name}: no MD_UPLINK events between upload snapshots, check media_uplink_node and etcp_dump=trace")
            initial, end = self.bounds[name]["before"], self.bounds[name]["after"]
            dt = (end["t"] - initial["t"]) / 1e6
            for kind in ("init", "init_response", "keepalive", "ping_pong", "session", "first", "retry", "parity", "feedback", "other", "service"):
                stats.setdefault(kind + "_bytes", 0)
            stats.setdefault("service_packets", 0)
            stats.setdefault("local_packets", 0)
            stats.setdefault("local_bytes", 0)
            if "origin_route_bytes" in stats or "transit_route_bytes" in stats:
                for side in ("origin", "transit"):
                    for service in ("route", "media", "cm"):
                        stats.setdefault(side + "_" + service + "_bytes", 0)
            stats.setdefault("ncd_conflicts_run", 0)
            for key in ("missing_events", "unmatched_init", "after_close", "detached_init", "detached_bytes"):
                stats.setdefault("ncd_" + key, 0)
            row = dict(node=name, interval_s=dt, offered_kbps=round(stats["udp_bytes"] * .008 / dt, 1),
                       interface_bytes=nodes[name].get("eth0_tx"), **dict(sorted(stats.items())))
            if len(self.shapers[name]) == 1:
                delta = {key: end[key] - initial[key] for key in ("bytes", "packets", "drops")}
                if min(delta.values()) >= 0:
                    row.update(sent_bytes=delta["bytes"], sent_packets=delta["packets"], drops=delta["drops"],
                               queue_change=end["qlen"] - initial["qlen"])
                    # Снимки tc и uasync несинхронны. Здесь же видны посторонние пакеты на интерфейсе.
                    row["packet_gap"] = stats["udp_packets"] - row["sent_packets"] - row["drops"] - row["queue_change"]
            summary.append(row)
        write_csv(directory / "uplink.csv", summary)
        write_csv(directory / "uplink_seconds.csv", rows)
        write_csv(directory / "ncd_attempts.csv", list(self.paths.values()))
        return dict(nodes=len(summary), udp_bytes=sum(q["udp_bytes"] for q in summary),
                    service_bytes=sum(q.get("service_bytes", 0) for q in summary))


def connection_history(events, names, attempts):
    """Связать запросы с действующим UP, сохранить и попытки, до DATA не дошедшие."""
    active, history = {}, []
    for e in sorted(events, key=lambda x: int(x["t"])):
        kind, t = e["event"], int(e["t"])
        key = e["node"], e.get("file"), e.get("peer")
        row = active.get(key)
        if kind == "cm_open":
            if row:
                row.update(close_us=t, reason="reopened")
            row = dict(receiver=e["node"], supplier=names.get(key[2], key[2]), file=key[1], block=e["block"],
                       open_us=t, requests=0)
            history.append(row)
            if int(e.get("rc", 0)):
                row.update(close_us=t, reason="open_failed")
                active.pop(key, None)
            else:
                active[key] = row
        elif not row:
            continue
        elif kind == "cm_close":
            row.update(close_us=t, reason=e["reason"], replacement=names.get(e.get("via"), e.get("via")))
            del active[key]
        elif kind == "cm_event":
            if e["event_code"] == "0":
                row.setdefault("up_us", t)
            else:
                row.update(close_us=t, reason="down" if e["event_code"] == "1" else "timeout")
                del active[key]
        elif kind == "probe" and e.get("reason") == "cm_refresh" and "up_us" in row:
            row["refresh_checks"] = row.get("refresh_checks", 0) + 1
            row.setdefault("first_refresh_id", e["id"])
            row.setdefault("refresh_after_up_ms", (t - row["up_us"]) / 1000)
        elif (kind == "confirm" or (kind == "request" and e.get("reserve") != "1" and e.get("kind") != "check")) and "up_us" in row:
            row["requests"] += 1
            row.setdefault("first_request_us", t)
            attempts[e["id"]].update(rx_open_us=row["open_us"], rx_up_us=row["up_us"])
    return history


def read_attempts(directory, names, nodes, routes, uplink=None, trails=None, slots=None):
    attempts, chunks, probes, samples, search, packets = {}, [], [], [], [], []
    for node in sorted(names.values()):
        folder = directory / node
        before_media = True
        nodes[node]["etcp_stalls_before_first_md_event"] = 0
        for path in (*sorted(folder.glob("utun-before-restart-*.log")), folder / "utun.log"):
            with path.open(errors="replace") as log:
                for line in log:
                    if uplink and "NCD_PATH t=" in line:
                        uplink.path(node, attributes(line.split("NCD_PATH ", 1)[1]))
                        continue
                    if uplink and "MD_UPLINK t=" in line:
                        uplink.add(node, attributes(line.split("MD_UPLINK ", 1)[1]))
                        continue
                    if uplink and "[ncd] addr conflict:" in line:
                        uplink.conflict(node)
                        continue
                    if before_media and "DATA path stalled" in line:
                        nodes[node]["etcp_stalls_before_first_md_event"] += 1
                    if "MD_ROUTE t=" in line:
                        fields = attributes(line.split("MD_ROUTE ", 1)[1])
                        fields["t"] = int(fields["t"])
                        if "peer" in fields:
                            fields["peer"] = names.get(fields["peer"], fields["peer"])
                        routes.append(dict(node=node, **fields))
                        continue
                    if "MD_PROBE t=" in line:
                        fields = attributes(line.split("MD_PROBE ", 1)[1])
                        if "peer" in fields:
                            fields["peer"] = names.get(fields["peer"], fields["peer"])
                        if "base_us" in fields:
                            for key in ("candidate", "others", "residual", "after"):
                                dt = fields["base_us" if key in ("candidate", "others") else "pause_us"]
                                fields[key + "_Bps"] = round(int(fields[key]) * 1e6 / int(dt))
                        probes.append(dict(node=node, **fields))
                        continue
                    if slots is not None and "MD_SLOT t=" in line:
                        fields = attributes(line.split("MD_SLOT ", 1)[1])
                        fields["peer"] = names.get(fields["peer"], fields["peer"])
                        slots.append(dict(node=node, **fields))
                        continue
                    if "MD_TX t=" in line:
                        samples.append(dict(node=node, **attributes(line.split("MD_TX ", 1)[1])))
                        continue
                    if "MD_WRITE t=" in line:
                        fields = attributes(line.split("MD_WRITE ", 1)[1])
                        stats = nodes[node]
                        stats["slow_writes"] = stats.get("slow_writes", 0) + 1
                        for key in ("wait_us", "io_us", "post_us"):
                            column = "slow_write_max_" + key
                            stats[column] = max(stats.get(column, 0), int(fields[key]))
                    if "download finished group=" in line:
                        fields = attributes(line.split("download finished ", 1)[1])
                        if fields["result"] == "0":
                            for key in ("wait_req_ms", "rx_bytes", "req_to_last_ms", "avg_mbps", "max_rx_gap_ms"):
                                nodes[node][key] = fields[key]
                    if "swarm WAITING_SOURCE block=" in line:
                        nodes[node]["waiting_source"] += 1
                    if "MD_SEARCH t=" in line:
                        search.append(dict(node=node, **attributes(line.split("MD_SEARCH ", 1)[1])))
                        continue
                    if "MD_EVENT t=" not in line:
                        continue
                    before_media = False
                    fields = attributes(line.split("MD_EVENT ", 1)[1])
                    uid = fields.pop("id")
                    event = fields.pop("event")
                    if nodes[node].get("role") == "coordinator" and event in ("request", "tx", "rx"):
                        raise ValueError(f"{node} участвовал в передаче файла как {event}, UUID {uid}")
                    if event == "late" and "limit" not in fields:
                        # Ранние журналы CM содержали только начальную позицию. Длину не угадываем.
                        search.append(dict(node=node, id=uid, event=event, **fields))
                        continue
                    if event in ("tx", "late"):
                        packets.append((event, int(fields["t"]), uid, int(fields["begin"]), int(fields["limit"]),
                                        fields.get("reason"), int(fields.get("tx_hops", 0)), names.get(fields.get("next_hop")),
                                        {k: fields.get(k) for k in ("tx_mask", "choice", "repeat_bytes",
                                                                   "credit_wait_us", "router_wait_us", "source_us", "path_bytes")}))
                        continue
                    if event == "cancel_rx" or event.startswith("seed_"):
                        search.append(dict(node=node, id=uid, event=event, **fields))
                        continue
                    if event == "rx":
                        if trails is not None and "trail" in fields:
                            trails[node, int(fields["t"]), int(fields["begin"])] = fields
                        chunks.append((int(fields["t"]), uid, int(fields["begin"]), int(fields["limit"])))
                        continue
                    if event in ("rx_cm", "tx_cm_open", "tx_up", "tx_cm", "request", "reserve_rx", "confirm", "received", "reply", "first", "result", "move", "drop"):
                        search.append(dict(node=node, id=uid, event=event, **fields))
                    row = attempts.setdefault(uid, {"id": uid})
                    if event == "confirm":
                        row.update(confirm_us=int(fields["t"]), confirm_mask=int(fields["mask"]))
                        continue
                    if event == "move":
                        row.setdefault("moves", []).append((int(fields["t"]), int(fields["remaining"])))
                        continue
                    if event == "trim":
                        continue
                    row[event + "_us"] = int(fields.pop("t"))
                    if event == "gap":
                        # Маска после переносов может отличаться от исходного запроса.
                        fields = {"gap_" + key: value for key, value in fields.items()}
                    if event == "request":
                        row["receiver"] = node
                        row["holder"] = names[fields.pop("peer")]
                    if event == "start" and "mask" in fields:
                        fields["actual_mask"] = fields.pop("mask")
                    if event == "received":
                        row["provider"] = node
                    row.update(fields)
    for event in search:
        row = attempts.get(event.get("id"))
        if row is None:
            continue
        if event["event"] == "granted":
            row.update(granted_us=int(event["t"]), granted_mask=int(event["mask"]))
        elif event["event"] == "handoff_wait":
            row.setdefault("previous", {})[event["previous_id"]] = int(event["mask"])
        elif event["event"] == "reserved":
            row.setdefault("reserved_us", int(event["t"]))
    connections = connection_history(search, names, attempts)
    for row in attempts.values():
        if "request_us" not in row:
            continue
        if row.get("provider", row["holder"]) != row["holder"]:
            raise ValueError(f"Другой отправитель для UUID {row['id']}")
        row.setdefault("result", "dropped" if "drop_us" in row else "unknown")
        for key, start, end in (
            ("rx_connect_ms", "rx_open_us", "rx_up_us"),
            ("rx_ready_to_request_ms", "rx_up_us", "confirm_us" if "confirm_us" in row else "request_us"),
            ("reservation_ms", "request_us", "granted_us"),
            ("slot_wait_ms", "reserved_us", "received_us"),
            ("tx_connect_ms", "tx_cm_open_us", "tx_up_us"),
            ("to_holder_ms", "confirm_us" if "confirm_us" in row else "request_us", "received_us"),
            ("to_start_ms", "received_us", "start_us"),
            ("to_first_ms", "request_us", "first_us"),
            ("first_data_ms", "enqueued_us", "first_us"),
            ("total_ms", "request_us", "result_us" if "result_us" in row else "drop_us"),
        ):
            if start in row and end in row:
                row[key] = (row[end] - row[start]) / 1000
        if "received_us" in row and "tx_up_us" in row:
            ready = max(row["tx_up_us"], row["received_us"])
            row["tx_wait_ms"] = (ready - row["received_us"]) / 1000
            if "enqueued_us" in row:
                row["tx_ready_to_data_ms"] = (row["enqueued_us"] - ready) / 1000
    return attempts, chunks, probes, samples, search, packets, connections


def write_routes(directory, requests, events, nodes, stop):
    """Связываем UUID CHECK и READY с двумя независимыми направлениями router.
    Для повторов показываем первую отметку каждого этапа и все исходные события.
    Состояние на момент тайм-аута не меняется от позднего прихода пакета.
    """
    packets, sessions = defaultdict(list), defaultdict(list)
    lookup = {}
    origin = requests[0]["request_us"]
    events.sort(key=lambda x: x["t"])
    starts = defaultdict(list)
    for node in nodes.values():
        node.update(route_handshake_local=0, route_handshake_transit=0)
    for e in events:
        e["time_s"] = (e["t"] - origin) / 1e6
        if e["stage"] == "window":
            continue
        if e["stage"] == "session":
            sessions[e["epoch"]].append(e)
            continue
        if int(e.get("handshake", 0)):
            if e["stage"] == "tx" and origin <= e["t"] and (not stop or e["t"] <= stop):
                counter = "route_handshake_local" if int(e["depth"]) == 1 else "route_handshake_transit"
                nodes[e["node"]][counter] += 1
            if e["stage"] == "tx" and e["handshake"] == "128" and e["depth"] == "1":
                starts[e["epoch"]].append(e)
            continue
        key = (e["epoch"], e["seq"])
        if e["stage"] == "queued":
            lookup[key] = (e["id"], e["leg"])
        if key in lookup:
            e["id"], e["leg"] = lookup[key]
            packets[lookup[key]].append(e)
    write_csv(directory / "route_events.csv", events)
    # Повторный START относится к каналу, который могут использовать несколько запросов.
    channels = {}
    for epoch, series in starts.items():
        first, last = series[0], series[-1]
        channels[epoch] = dict(epoch=epoch, node=first["node"], via=first["peer"], starts=len(series),
                               first_s=first["time_s"], last_s=last["time_s"], sessions=len(sessions[epoch]),
                               ready_s=sessions[epoch][0]["time_s"] if sessions[epoch] else None)
    rows = []
    for req in requests:
        if req["kind"] != "check":
            continue
        uid = req["id"]
        deadline = req.get("result_us", req.get("drop_us"))
        row = dict(id=uid, receiver=req["receiver"], holder=req["holder"], hops=req.get("hops"),
                   result=req["result"], request_s=(req["request_us"]-origin)/1e6)
        for leg in ("check", "reply"):
            path = packets.get((uid, leg))
            if not path:
                continue
            q = path[0]
            src = q["node"]
            dst = req["holder" if leg == "check" else "receiver"]
            marks = {"queued": q}
            if q["ready"] == "0":
                for e in sessions[q["epoch"]]:
                    if e["stage"] == "session" and e["t"] >= q["t"]:
                        marks["session"] = e
                        break
            for e in path:
                stage = e["stage"]
                if stage in ("tx", "rx") and e["node"] not in (src, dst):
                    stage = "relay_" + stage
                marks.setdefault(stage, e)
            prefix = leg + "_"
            for k in ("ready", "queued", "inflight", "limit", "no_route", "busy"):
                row[prefix+k] = q[k]
            row[prefix+"epoch"] = q["epoch"]
            row[prefix+"seq"] = q["seq"]
            row[prefix+"route"] = q.get("route")
            row[prefix+"queued_s"] = q["time_s"]
            channel = channels.get(q["epoch"])
            if channel:
                channel["destination"] = dst
                if deadline and req["result"] == "stall" and leg == "check":
                    channel.setdefault("first_timeout_s", (deadline-origin)/1e6)
            row[prefix+"sends"] = sum(e["stage"] == "tx" and e["node"] == src for e in path)
            row[prefix+"via"] = marks.get("tx", {}).get("peer")
            row[prefix+"relay"] = marks.get("relay_rx", {}).get("node")
            row[prefix+"relay_queue"] = marks.get("transit", {}).get("depth")
            for stage, e in marks.items():
                row[prefix+stage+"_ms"] = (e["t"]-q["t"])/1000
            if req["result"] != "stall" or deadline is None or q["t"] > deadline:
                continue
            # Первый наблюдавшийся проход. Повторный TX сам по себе не доказывает потерю первого.
            state = "session_wait" if q["ready"] == "0" else "source_queue"
            for stage, label in (("session", "source_queue"), ("tx", "first_link"), ("relay_rx", "relay"),
                                 ("relay_tx", "second_link"), ("rx", "decode"), ("decoded", "order"), ("deliver", "app")):
                if stage in marks and marks[stage]["t"] <= deadline:
                    state = label
            row["at_timeout"] = prefix + state
        if req["result"] == "stall":
            row.setdefault("at_timeout", "unmapped")
        rows.append(row)
    for epoch, channel in channels.items():
        if "first_timeout_s" in channel:
            channel["starts_after_timeout"] = sum(e["time_s"] > channel["first_timeout_s"] for e in starts[epoch])
    write_csv(directory / "route_sessions.csv", list(channels.values()))
    write_csv(directory / "probe_routes.csv", rows)
    return dict(channels=len(channels), starts=sum(len(v) for v in starts.values()),
                routes=dict(Counter(r.get("check_route") or "unknown" for r in rows)),
                check_relays=dict(Counter(r["check_relay"] for r in rows if r.get("check_relay"))),
                reply_relays=dict(Counter(r["reply_relay"] for r in rows if r.get("reply_relay"))),
                checks=len(rows), mapped=sum("check_ready" in r for r in rows),
                at_timeout=dict(Counter(r["at_timeout"] for r in rows if "at_timeout" in r)))


def write_uploads(directory, uploads, origin):
    """Потери в TBF считаем между снимками одного ограничителя."""
    previous = {}
    for u in uploads:
        u["time_s"] = (u["t"] - origin)/1e6
        old = previous.get(u["node"])
        previous[u["node"]] = u
        if not old or old["handle"] != u["handle"] or u["t"] <= old["t"]:
            continue
        delta = [u[k]-old[k] for k in ("bytes", "packets", "drops")]
        if min(delta) < 0:
            continue
        sent, packets, drops = delta
        u["sent_Bps"] = round(sent*1e6/(u["t"]-old["t"]))
        u["interval_drops"] = drops
        if packets + drops:
            u["drop_pct"] = round(100*drops/(packets+drops), 2)
    write_csv(directory / "upload.csv", uploads)


def annotate_retries(attempts, events):
    """Отметить назначения после тайм-аута пробы до нового ответа READY или DONE."""
    timeouts, last_map = {}, {}
    for e in sorted(events, key=lambda x: int(x["t"])):
        r = attempts.get(e.get("id"), {})
        if "request_us" not in r:
            continue
        key = r["receiver"], r["file"], r["block"], r["holder"]
        t = int(e["t"])
        if e["event"] == "timeout":
            timeouts[key] = (t, int(e["retry_ms"])*1000)
        elif e["event"] == "offer" or (e["event"] == "result" and e["result"] in ("ok", "gap")):
            timeouts.pop(key, None)
            last_map[key] = t
        elif e["event"] == "request" and r["kind"] != "check":
            # DONE от параллельной выдачи мог прийти до истечения пробы.
            if key in last_map:
                r["map_age_ms"] = (t-last_map[key])/1000
            if key in timeouts:
                start, delay = timeouts[key]
                if t-start < delay:
                    r["after_timeout_ms"] = (t-start)/1000
        elif e["event"] == "assigned":
            r["assigned_us"] = t
            last_map.pop(key, None)


def transfer_diagnostics(directory, attempts, events, chunks, packets, origin, stop_us):
    """Сопоставить отправку и приём частей по UUID и смещению на общей шкале BOOTTIME стенда."""
    annotate_retries(attempts, events)
    received = {}
    first = {}
    cancels = defaultdict(list)
    moves = {}
    comparisons = {}
    late = {}
    sent = []
    for t, uid, begin, end in sorted(chunks):
        received[uid, begin, end] = t
        first.setdefault((uid, begin // 4096 % 8), t)
    for e in sorted(events, key=lambda x: int(x["t"])):
        uid = e.get("id")
        if e["event"] == "comparison":
            old, new = attempts.get(e["previous_id"], {"id": e["previous_id"]}), attempts[uid]
            new["trial_of"] = old["id"]
            new["trial_lane"] = int(e["lane"])
            comparisons[uid] = dict(time_s=(int(e["t"])-origin)/1e6, receiver=new["receiver"], block=new["block"],
                                    lane=e["lane"], old=old.get("holder", e.get("via")), new=new["holder"], id=uid, previous_id=old["id"],
                                    duplicate_bytes=0, trial_accepted_bytes=0, trial_late_bytes=0,
                                    trial_unobserved_bytes=0, decision="pending")
        elif e["event"] == "comparison_start" and uid in comparisons:
            comparisons[uid].update({k: int(e[k]) for k in ("old_rtt_tb", "new_rtt_tb", "duration_tb", "startup_tb")})
        elif e["event"] == "comparison_end" and uid in comparisons:
            pair = comparisons[uid]
            pair.update({k: e.get(k) for k in ("decision", "reason", "old_bytes", "new_bytes", "old_cursor", "new_cursor", "elapsed_ms")})
            trial = attempts[uid]
            end = trial["comparison_end_us"] = int(e["t"])
            # md_comparison_finish пишет решение до вызова md_trim. Полосу снимает первый
            # move проигравшего. Только срез владения ждёт move, замер скоростей уже закрыт.
            if pair["reason"] in ("timer", "complete", "no_data") and pair["decision"] in ("current", "trial"):
                loser = trial if pair["decision"] == "current" else attempts.get(pair["previous_id"], {})
                for when, remaining in loser.get("moves", ()):
                    if when >= end:
                        if not remaining & (1 << trial["trial_lane"]):
                            trial["comparison_release_us"] = when
                        break
        elif e["event"] == "cancel_rx":
            cancels[uid].append((int(e["t"]), int(e["cancel_mask"])))
        elif e["event"] == "handoff" and "next_id" in e:
            old, new = attempts.get(uid, {}), attempts.get(e["next_id"], {})
            lane, t = int(e["lane"]), int(e["t"])
            start = first.get((e["next_id"], lane))
            # md_attach сначала отправляет новый запрос, затем снимает полосу и фиксирует назначение.
            # Если срез попал внутрь этой операции, до move владельцем остаётся прежний запрос.
            if new.get("request_us", t + 1) <= t <= new.get("assigned_us", 0):
                for when, remaining in old.get("moves", ()):
                    if t <= when <= new["assigned_us"] and not remaining & (1 << lane):
                        new.setdefault("lane_start_us", {})[lane] = when
                        break
            moves[uid, lane] = dict(time_s=(t-origin)/1e6, receiver=e["node"], old=old.get("holder"), new=new.get("holder"),
                                    **{k: e[k] for k in ("id", "next_id", "lane", "offset", "reason", "age_ms", "idle_ms",
                                                        "window_idle_ms", "old_rate", "new_rate", "received", "old_mask")},
                                    interval_tb=e.get("interval_tb"), first_tb=e.get("first_tb"),
                                    next_result=new.get("result"), after_timeout_ms=new.get("after_timeout_ms"),
                                    next_first_ms=(start-t)/1000 if start else None,
                                    next_rx_bytes=0, inflight_bytes=0, after_move_bytes=0, late_bytes=0)
    successors = {(m["next_id"], lane): m for (_, lane), m in moves.items()}
    for _, uid, begin, end in chunks:
        m = successors.get((uid, begin // 4096 % 8))
        if m:
            m["next_rx_bytes"] += end-begin
    for event, t, uid, begin, end, reason, hops, hop, selection in packets:
        # DATA может объединять соседние части разных полос с разной судьбой.
        while begin < end:
            stop = min(end, (begin // 4096 + 1)*4096)
            if event == "tx":
                sent.append((t, uid, begin, stop, hops, hop, selection))
            else:
                late[uid, begin, stop] = (t, reason)
            begin = stop
    totals = Counter()
    rows = []
    routes = defaultdict(Counter)
    for t, uid, begin, end, hops, hop, selection in sorted(sent, key=lambda packet: packet[0]):
        r = attempts.get(uid, {})
        lane = begin // 4096 % 8
        m = moves.get((uid, lane))
        cut = origin + round(m["time_s"]*1e6) if m else r.get("drop_us", r.get("result_us"))
        cancel = next((at for at, mask in cancels[uid] if not mask or mask & (1 << lane)), None)
        key = uid, begin, end
        rx = received.get(key)
        discard, reason = late.get(key, (None, None))
        status = "accepted" if rx else "late" if discard else "unobserved"
        n = end-begin
        # Логи продолжаются при остановке стенда. Отделяем эти события от результата на дедлайн.
        at_stop = None
        if stop_us:
            at_stop = "not_sent" if t > stop_us else status if (rx or discard or 0) <= stop_us else "unobserved"
        totals[status] += n
        if uid in comparisons and lane == int(comparisons[uid]["lane"]):
            comparisons[uid]["trial_" + status + "_bytes"] += n
        if hops and hop:
            routes[hop]["direct" if hops == 1 else "transit"] += n
            routes[hop][status] += n
        else:
            routes["unknown"][status] += n
        if not rx and m:
            m["inflight_bytes" if t <= cut else "after_move_bytes"] += n
            if discard:
                m["late_bytes"] += n
        rows.append(dict(time_s=(t-origin)/1e6, id=uid, receiver=r.get("receiver"), holder=r.get("holder"), lane=lane,
                         **selection,
                         tx_hops=hops or None, next_hop=hop, begin=begin, bytes=n, status=status, status_at_stop=at_stop,
                         reason=reason, cause=m["reason"] if m else r.get("result"),
                         tx_minus_cut_ms=(t-cut)/1000 if cut else None, cancel_delay_ms=(cancel-cut)/1000 if cancel and cut else None,
                         delivery_ms=((rx or discard)-t)/1000 if rx or discard else None))
    for (uid, begin, end), (at, reason) in late.items():
        if reason != "duplicate":
            continue
        for trial, pair in comparisons.items():
            if uid not in (trial, pair["previous_id"]) or begin // 4096 % 8 != int(pair["lane"]):
                continue
            if attempts[trial]["request_us"] <= at <= attempts[trial].get("comparison_end_us", at):
                pair["duplicate_bytes"] += end-begin
                break
    write_csv(directory / "comparisons.csv", list(comparisons.values()))
    write_csv(directory / "pieces.csv", rows)
    write_csv(directory / "handoffs.csv", list(moves.values()))
    retries = [r for r in attempts.values() if "after_timeout_ms" in r]
    queues = Counter(e.get("decision") for e in events if e["event"] == "queue")
    choices = {e["id"]: e["decision"] for e in events if e["event"] == "choose"}
    ready = [r for r in retries if choices.get(r["id"]) in ("ready", "proven_ready")]
    return dict(periodic_checks=sum(e["event"] == "probe" and e.get("reason") == "periodic" for e in events),
                comparisons=dict(Counter(r["decision"] for r in comparisons.values())),
                comparison_pauses=sum(e["event"] == "comparison_pause" for e in events),
                comparison_resumes=dict(Counter(e["reason"] for e in events if e["event"] == "comparison_resume")),
                comparison_duplicate_bytes=sum(r["duplicate_bytes"] for r in comparisons.values()),
                trial_late_bytes=sum(r["trial_late_bytes"] for r in comparisons.values()),
                trial_accepted_bytes=sum(r["trial_accepted_bytes"] for r in comparisons.values()),
                next_hop_bytes=dict(routes), deferred=queues["defer"], resumed=queues["resume"], ready_after_timeout=len(ready),
                ready_without_fresh_map=sum(r.get("map_age_ms", 1000) >= 1000 for r in ready),
                after_timeout=len(retries), after_timeout_no_rx=sum("first_us" not in r for r in retries),
                piece_bytes=dict(totals), handoffs=dict(Counter(m["reason"] for m in moves.values())),
                no_progress=sum(not m["next_rx_bytes"] for m in moves.values()))


def write_search(directory, names, attempts, events, origin):
    """Сводим решения обеих сторон по UUID. Начало шкалы совпадает с snapshots.csv."""
    rows = []
    for event in sorted(events, key=lambda e: int(e["t"])):
        fields = event.copy()
        t = int(fields.pop("t"))
        node = fields.pop("node")
        uid = fields.pop("id", "")
        attempt = attempts.get(uid, {})
        for key in ("peer", "via", "author", "receiver"):
            if key in fields:
                fields[key] = names.get(fields[key], fields[key])
        local = "" if fields["event"] in ("received", "reply") else node
        # UUID принадлежит входящему запросу, поиск в обратную сторону ведёт сам узел.
        reverse = fields["event"] == "inbound" or (fields["event"] == "candidate" and fields.get("origin") == "request")
        receiver = fields.pop("receiver", node if reverse else attempt.get("receiver", local))
        peer = attempt.get("holder", "") if node == receiver else receiver
        rows.append(dict(time_s=(t-origin)/1e6, node=node, receiver=receiver, event=fields.pop("event"),
                         peer=fields.pop("peer", peer), via=fields.pop("via", ""), origin=fields.pop("origin", ""),
                         decision=fields.pop("decision", ""), reason=fields.pop("reason", ""), result=fields.pop("result", ""),
                         block=fields.pop("block", attempt.get("block", "")), file=fields.pop("file", attempt.get("file", "")),
                         id=uid, kind=fields.pop("kind", attempt.get("kind", "")), **fields))
    write_csv(directory / "search.csv", rows)
    write_search_log(directory, rows)
    return write_planner(directory, rows, attempts)


def write_plan_feedback(directory, rows):
    """По номеру снимка связываем отправку, приём и основанные на нём рекомендации.
    Задержка до координатора измеряется часами стенда, возраст ответа часами получателя.
    В одном ответе может быть несколько советов или только подтверждение без советов.
    """
    samples = {}
    latest = {}
    replies = Counter()
    for r in rows:
        event = r["event"]
        if event not in ("plan_status", "plan_seen", "plan_lag", "plan_edge", "plan_received"):
            continue
        edge = event == "plan_edge"
        reply = event == "plan_received"
        serial = r.get("report" if edge or reply else "serial")
        if not serial:
            continue
        client_event = event == "plan_status" or reply
        source = r["receiver"] if edge else r["node"] if client_event else r["peer"]
        leader = r["peer"] if client_event else r["node"]
        key = source, leader, r["file"], r["block"], serial
        row = samples.setdefault(key, dict(node=source, coordinator=leader, file=r["file"], block=r["block"],
                                           serial=serial, sent_s=None, received_s=None, delay_ms=None, recommendations=0,
                                           compared=0, unrequested=0, fresh_edges=0, late_edges=0))
        target = source, r["file"], r["block"]
        if event == "plan_status":
            row.update(sent_s=float(r["time_s"]), send_rc=r["rc"])
            want, repair = r.get("want", ""), r.get("repair", "")
            latest[target] = int(want) | int(repair) if want != "" and repair != "" else None
        elif event == "plan_seen" and row["received_s"] is None:
            row.update(received_s=float(r["time_s"]), accepted=r["rc"], want=r["want"], repair=r["repair"], reserved=r["reserved"])
        elif event == "plan_lag":
            row.update({name: r[name] for name in ("child", "mask", "ready", "acked", "growth", "span_ms", "idle_ms")})
        elif reply:
            age, count = int(r["age_ms"]), int(r["count"])
            mode = r["decision"]
            row.setdefault("first_reply_ms", age)
            row["last_reply_ms"] = age
            row[mode+"_edges"] += count
            if source != leader:
                replies[mode+"_replies"] += 1
                replies[mode+"_edges"] += count
        elif edge:
            row["recommendations"] += 1
            row.setdefault("first_decision_s", float(r["time_s"]))
            # На момент решения более новый статус мог ещё идти к координатору.
            # Даже после смены координатора последнюю потребность задаёт получатель.
            need = latest.get(target)
            if need is not None and r.get("mask"):
                row["compared"] += 1
                row["unrequested"] += int(not (need & int(r["mask"])))
    if not samples:
        return {}
    times = []
    advice = {"within_2s": dict(compared=0, unrequested=0), "over_2s": dict(compared=0, unrequested=0)}
    for row in samples.values():
        if row["node"] == row["coordinator"] or row["sent_s"] is None or row["received_s"] is None:
            continue
        delay = round((row["received_s"] - row["sent_s"]) * 1000, 3)
        row["delay_ms"] = delay
        times.append(delay)
        counts = advice["over_2s" if delay > 2000 else "within_2s"]
        counts["compared"] += row["compared"]
        counts["unrequested"] += row["unrequested"]
    write_csv(directory / "plan_feedback.csv", list(samples.values()))
    times.sort()
    return dict(matched=len(times), median_ms=median(times) if times else None,
                p90_ms=times[int((len(times)-1)*.9)] if times else None,
                over_2s=sum(t > 2000 for t in times), advice=advice, replies=dict(replies))


def write_plan_modes(directory, rows):
    """Проверяем новые запросы каждого файла. Подтверждение уже согласованного входа разрешено в обоих режимах."""
    modes, authors, log = {}, {}, []
    local, resumed = set(), set()
    counts = Counter()
    # assigned идёт после успешной отправки request с тем же UUID.
    planned = {r["id"] for r in rows if r["event"] == "assigned" and str(r.get("planned")) == "1"}
    for r in rows:
        event = r["event"]
        if event not in ("begin", "plan_select", "plan_local", "plan_mode", "request"):
            continue
        node = r["node"]
        key = node, r.get("file", "")
        mode = modes.get(key)
        if event == "begin":
            authors[key] = r.get("author")
            mode = r.get("mode")
        elif event == "plan_select":
            mode = mode or "managed"
        elif event == "plan_local":
            mode = "local"
            local.add(node)
        elif event == "plan_mode":
            mode = r["mode"]
            if mode == "local":
                local.add(node)
            elif mode == "managed" and modes.get(key) == "local":
                resumed.add(node)
        else:
            if mode not in ("local", "managed") or r.get("kind") == "prefix":
                continue
            via_plan = r["id"] in planned
            bootstrap = r.get("peer") == authors.get(key) and r.get("kind") in ("check", "primary")
            if mode == "local" and not via_plan:
                counts["local_requests"] += 1
                continue
            if mode == "managed" and (via_plan or bootstrap):
                counts["planned_requests" if via_plan else "author_requests"] += 1
                continue
            counts["violations"] += 1
            event = "plan_in_local" if via_plan else "local_in_managed"
        modes[key] = mode
        if mode:
            log.append(dict(time_s=r.get("time_s"), node=node, file=key[1], mode=mode, event=event, peer=r.get("peer"),
                            reason=r.get("reason"), inflight=r.get("inflight"), session=r.get("session"), id=r.get("id")))
    if log:
        write_csv(directory / "plan_modes.csv", log)
    return dict(fallback=sorted(local), resumed=sorted(resumed), violations=counts["violations"],
                author_requests=counts["author_requests"], planned_requests=counts["planned_requests"],
                local_requests=counts["local_requests"])


def write_planner(directory, rows, attempts):
    """Отделяем предложение от попытки RESERVE и от реально начавшегося приёма."""
    totals = Counter()
    decisions = Counter()
    listeners = set()
    autonomous = set()
    planned = []
    for row in rows:
        event = row["event"]
        if event.startswith("plan_"):
            totals[event] += 1
        if event == "plan_select":
            listeners.add(row["node"])
        if event == "plan_local":
            autonomous.add(row["node"])
        if event == "plan_try":
            decisions[row["decision"]] += 1
        if event != "assigned" or str(row.get("planned")) != "1":
            continue
        r = attempts.get(row["id"], {})
        planned.append(dict(time_s=row["time_s"], receiver=row["receiver"], supplier=row["peer"],
                            block=row["block"], mask=row["mask"], repair=int(row["repair"]), id=row["id"],
                            reserve=int(r.get("reserve", 0)), granted=int("granted_us" in r),
                            confirmed=int("confirm_us" in r), first_data=int("first_us" in r),
                            reservation_ms=r.get("reservation_ms"), first_ms=r.get("to_first_ms"), result=r.get("result")))
    if planned:
        write_csv(directory / "planned.csv", planned)
    return dict(participants=len(listeners), autonomous=sorted(autonomous), events=dict(totals), decisions=dict(decisions),
                feedback=write_plan_feedback(directory, rows), modes=write_plan_modes(directory, rows),
                attempts=len(planned), reservations=sum(p["reserve"] for p in planned),
                granted=sum(p["granted"] for p in planned), started=sum(p["first_data"] for p in planned),
                replacements=sum(p["repair"] for p in planned),
                replacements_started=sum(p["repair"] and p["first_data"] for p in planned))


def write_search_log(directory, rows):
    """Записать журнал поиска из событий опыта или сохранённых строк search.csv."""
    columns = ("peer via origin ahead check decision reason result kind author width data_limit depth holders hops rtt_tb rate mask "
               "event_code connected rc mode requested pending_mask used twice finished owner locked repeat_ok candidates recovery policy options "
               "budget suspended pressure_mask streak backlog growth demand eligible behind "
               "serial report want repair root reserved active free done leave child span_ms parts parent rate_kib "
               "found acked from frontier written incoming_id after_confirm_ms late eta_ms next_ms stalled catchup fits repeat_bytes slots "
               "author_move guided control_bytes removed planned repair root want reserved free done leave parent rate_kib rtt_ms path "
               "timeout_ms pending_block active slot_limit count position hint_mask parts lead_parts advised author_delay_ms reply available complete ready selected hints "
               "route_queue route_pending no_route remote_busy elapsed_ms expired_ms retry_ms lane offset idle_ms remaining reuse suppliers "
               "inflight request_end sent interval_tb first_tb next_id age_ms window_idle_ms old_rate new_rate received old_mask cancel_mask "
               "shared previous_id old_rtt_tb new_rtt_tb duration_tb startup_tb old_bytes new_bytes old_cursor new_cursor "
               "unacked ack enqueued queued queue_ms flight_ms pair_used pair_window pair_blocked transit probing preparing crypto_wait waiter link_q watchdog").split()
    with (directory / "search.log").open("w", encoding="utf-8") as log:
        for row in rows:
            detail = " ".join(f"{key}={row[key]}" for key in columns if row.get(key) not in (None, "", "-"))
            print(f'{float(row["time_s"]):10.6f} receiver={row["receiver"]} node={row["node"]} file={row["file"][:8]} '
                  f'block={row["block"]} id={row["id"][:8] or "-"} {row["event"]:<15} {detail}'.rstrip(), file=log)


def add_range(ranges, begin, end):
    """Добавить [begin,end) в отсортированное объединение. После рестарта возможен повтор."""
    if not 0 <= begin < end:
        raise ValueError(f"Некорректный диапазон RX {begin}..{end}")
    new = end - begin
    i = 0
    while i < len(ranges) and ranges[i][1] < begin:
        i += 1
    while i < len(ranges) and ranges[i][0] <= end:
        left, right = ranges.pop(i)
        new -= min(right, end) - max(left, begin)
        begin, end = min(left, begin), max(right, end)
    ranges.insert(i, (begin, end))
    return new


def phase(row, at):
    """Последний наблюдаемый этап на границе среза, без данных из будущего."""
    for key in ("result", "drop", "first", "reply", "enqueued", "start", "received", "confirm", "granted", "reserved", "reserve_rx", "request"):
        if row.get(key + "_us", at + 1) <= at:
            if key == "result":
                return row["result"]
            if key == "granted":
                return "connecting"
            if key == "request" and row.get("reserve") == "1":
                return "reserving"
            if key == "reply":
                return "reply_" + row["reply"]
            return key


def mask_at(row, at):
    mask = int(row.get("mask", 0))
    for t, remaining in row.get("moves", ()):
        if t <= at:
            mask = remaining
    for event in ("granted", "confirm"):
        if row.get(event + "_us", at + 1) <= at:
            mask &= row[event + "_mask"]
    for lane, start in row.get("lane_start_us", {}).items():
        if at < start:
            mask &= ~(1 << lane)
    return mask


def trial_at(row, current, lane, at):
    until = row.get("comparison_release_us", row.get("comparison_end_us", at))
    return row.get("trial_of") == current and row["trial_lane"] == lane and at <= until


def snapshots(directory, nodes, requests, chunks, owner, size, verified, restarts, stop):
    """Общая шкала CLOCK_BOOTTIME. Включаем и короткие запросы между двумя границами."""
    origin = requests[0]["request_us"]
    pending = deque(requests)
    chunks = deque(sorted(chunks))
    active, last = {}, {}
    partners = defaultdict(list)
    replacements = defaultdict(list)
    for r in requests:
        for old, mask in r.get("previous", {}).items():
            replacements[old].append((r["id"], mask))
            replacements[r["id"]].append((old, mask))
        if "trial_of" in r:
            partners[r["trial_of"]].append(r)
            partners[r["id"]].append(r)
    total = Counter({owner: size})
    byte_wait_us = Counter()
    ranges = defaultdict(list)
    lane_bytes = defaultdict(lambda: [0]*8)
    stripe_total, stripe_last = Counter(), {}
    striped = sorted({(r["receiver"], r["block"]) for r in requests if r.get("cursors")})
    previous = origin
    with (directory / "snapshots.csv").open("w", newline="") as ns, \
            (directory / "flows.csv").open("w", newline="") as fs, \
            (directory / "stripes.csv").open("w", newline="") as ls, \
            (directory / "chunks.csv").open("w", newline="") as cs:
        stripes = csv.writer(ls)
        stripes.writerow("time_s node block lane received_bytes rx_Bps current_holder last_holder".split())
        packets = csv.writer(cs)
        packets.writerow("time_s holder receiver id block begin end new_bytes lane".split())
        network, flows = csv.writer(ns), csv.writer(fs)
        network.writerow("time_s node received_bytes size_bytes rx_Bps delivered_Bps idle_s state sources waiting".split())
        flows.writerow("time_s holder receiver id block start end hops new_bytes rx_Bps idle_s phase active mask lane_bytes".split())
        while previous < stop:
            at = min(previous + 1000000, stop)
            elapsed = (at - origin) / 1e6
            seconds = (at - previous) / 1e6
            while pending and pending[0]["request_us"] <= at:
                row = pending.popleft()
                active[row["id"]] = row
                if row.get("cursors"):
                    lane_bytes[row["id"]] = list(map(int, row["cursors"].split(",")))
            stripe_delta, owners = Counter(), {}
            incoming, outgoing, delta = Counter(), Counter(), Counter()
            sources, waiting = defaultdict(Counter), defaultdict(set)
            while chunks and chunks[0][0] <= at:
                t, uid, begin, end = chunks.popleft()
                if uid not in active:
                    raise ValueError(f"RX без активного запроса {uid} при t={t}")
                row = active[uid]
                dst, src = row["receiver"], row["holder"]
                if row.get("cursors"):
                    lane = begin // 4096 % 8
                    cursors = lane_bytes[uid]
                    n = cursors[lane]
                    expected = (n // 4096 * 8 + lane)*4096 + n % 4096
                    if not mask_at(row, t) & (1 << lane) or begin != expected or (end-1)//4096 != begin//4096:
                        raise ValueError(f"RX вне полосы {uid} lane={lane} expected={expected} got={begin}..{end}")
                    cursors[lane] += end-begin
                    # До снятия прежней выдачи обе стороны переноса могут первыми
                    # доставить очередную часть. Карта приёма у полосы одна.
                    for other, mask in replacements.get(uid, ()):
                        if mask & (1 << lane) and other in active and active[other]["request_us"] <= t:
                            lane_bytes[other][lane] = cursors[lane]
                    # Одна карта приёма для пары с явно зарегистрированной пробой.
                    for trial in partners.get(uid, ()):
                        if trial["request_us"] <= t <= trial.get("comparison_end_us", t) and int(trial["mask"]) & (1 << lane):
                            other = trial["trial_of"] if uid == trial["id"] else trial["id"]
                            lane_bytes[other][lane] = cursors[lane]
                count = add_range(ranges[dst, row["file"], row["block"]], begin, end)
                packets.writerow([(t - origin) / 1e6, src, dst, uid, row["block"], begin, end, count, begin // 4096 % 8 if row.get("cursors") else ""])
                if count:
                    if row.get("cursors"):
                        key = dst, row["block"], lane
                        stripe_total[key] += count
                        stripe_delta[key] += count
                        stripe_last[key] = src
                    last[dst] = last[uid] = t
                    delta[uid] += count
                    incoming[dst] += count
                    outgoing[src] += count
                    sources[dst][src] += count
                    total[dst] += count
                    byte_wait_us[dst] += count * (t - origin)
                    # Отдельно от периодического опроса статуса и проверки SHA-256.
                    for percent in (50, 90, 100):
                        if total[dst]*100 >= size*percent:
                            nodes[dst].setdefault(f"rx_{percent}_s", (t - origin) / 1e6)
            for uid, row in list(active.items()):
                dst, src = row["receiver"], row["holder"]
                stage = phase(row, at)
                live = stage != "drop" and row.get("result_us", at + 1) > at
                if row["request_us"] < restarts.get(dst, 0) <= at and live:
                    stage, live = "restart", False
                if live and row.get("kind") != "check":
                    if not delta[uid]:
                        waiting[dst].add(src)
                    if row.get("cursors"):
                        mask = mask_at(row, at)
                        for lane, n in enumerate(lane_bytes[uid]):
                            offset = (n // 4096 * 8 + lane)*4096 + n % 4096
                            if mask & (1 << lane) and offset < int(row["end"]):
                                key = dst, row["block"], lane
                                if key in owners:
                                    other = owners[key]
                                    # Тень при переносе ждёт первую часть. До снятия прежней
                                    # выдачи именно она остаётся владельцем в срезе полосы.
                                    if row.get("previous", {}).get(other["id"], 0) & (1 << lane):
                                        continue
                                    if other.get("previous", {}).get(uid, 0) & (1 << lane):
                                        owners[key] = row
                                        continue
                                    if trial_at(other, uid, lane, at):
                                        owners[key] = row
                                        continue
                                    if not trial_at(row, other["id"], lane, at):
                                        raise ValueError(f"Два поставщика полосы {key} в {elapsed} с, {other['id']} и {uid}")
                                    continue
                                owners[key] = row
                started = row.get("start_us", at + 1) <= at
                idle = (at - last.get(uid, row["request_us"])) / 1e6
                flows.writerow([elapsed, src, dst, uid, row["block"], row.get("actual_start", row["start"]) if started else row["start"],
                                row.get("actual_end", row["end"]) if started else row["end"], row.get("hops", ""),
                                delta[uid], round(delta[uid] / seconds, 2), idle, stage, int(live), mask_at(row,at),
                                " ".join(map(str,lane_bytes[uid])) if uid in lane_bytes else ""])
                if not live:
                    del active[uid]
                    last.pop(uid, None)
                    lane_bytes.pop(uid,None)
            for node, block in striped:
                for lane in range(8):
                    key = node, block, lane
                    stripes.writerow([elapsed, node, block, lane, stripe_total[key], round(stripe_delta[key]/seconds, 2),
                                      owners.get(key, {}).get("holder", ""), stripe_last.get(key, "")])
            for node in sorted(nodes):
                state = "author" if node == owner else "receiving" if incoming[node] else "waiting"
                if verified.get(node, at + 1) <= at:
                    state = "verified"
                elif node != owner and total[node] == size:
                    state = "received"
                idle = (at - last.get(node, origin)) / 1e6 if state in ("waiting", "receiving") else ""
                rates = " ".join(f"{src}={round(n / seconds, 2)}" for src, n in sorted(sources[node].items()))
                network.writerow([elapsed, node, total[node], size, round(incoming[node] / seconds, 2),
                                  round(outgoing[node] / seconds, 2), idle, state, rates, " ".join(sorted(waiting[node]))])
            previous = at
    for node in nodes:
        if node != owner:
            nodes[node]["missing_bytes"] = size - total[node]
            nodes[node]["mean_byte_s"] = (byte_wait_us[node] + (size - total[node]) * (stop - origin)) / size / 1e6
    return [n for n in verified if total[n] != size]


def slot_notices(search, chunks, stop):
    """Связать отказ, подсказку и новый REQ. Полезными считаем только новые байты к отсечке."""
    waits, offers, requests = {}, {}, {}
    for e in search:
        if float(e["time_s"]) > stop:
            continue
        uid, kind = e["id"], e["event"]
        if kind == "slot_wait":
            waits[uid] = e
        elif kind == "slot_offer":
            offers[uid] = dict(time_s=e["time_s"], id=uid, holder=e["node"], receiver=e["peer"], mask=e["mask"],
                               wait_ms=e["elapsed_ms"], control_bytes=int(e["control_bytes"]), decision="unobserved",
                               next_id="", request_ms=None, first_ms=None, useful_bytes=0)
        elif kind == "slot_received" and uid in offers:
            offers[uid]["decision"] = e["decision"]
        elif kind == "slot_use" and e["previous_id"] in offers:
            row = offers[e["previous_id"]]
            requests[uid] = row
            row.update(next_id=uid, request_ms=round((float(e["time_s"])-float(row["time_s"]))*1000, 3))
    for p in chunks:
        row = requests.get(p["id"])
        t = float(p["time_s"])
        if row and t <= stop and int(p["new_bytes"]):
            if row["first_ms"] is None:
                row["first_ms"] = round((t-float(row["time_s"]))*1000, 3)
            row["useful_bytes"] += int(p["new_bytes"])
    results = list(offers.values())
    return results, dict(waits=len(waits), offers=len(results), decisions=dict(Counter(r["decision"] for r in results)),
                         requests=len(requests), useful=sum(bool(r["useful_bytes"]) for r in results),
                         useful_bytes=sum(r["useful_bytes"] for r in results), control_bytes=sum(r["control_bytes"] for r in results))


def ingress_samples(path):
    """Монотонные счётчики namespace. Старые прогоны без них показывают только полезный приём."""
    data = defaultdict(list)
    if path.is_file():
        with path.open() as stream:
            for row in csv.DictReader(stream):
                node = row["node"]
                points = data[node]
                at, value = int(row["t_us"]), int(row["rx_bytes"])
                if value < 0 or (points and (at <= points[-1][0] or value < points[-1][1])):
                    raise ValueError(f"{node}: нарушен порядок измерений eth0 в {at} мкс")
                points.append((at, value))
    return data


def ingress_at(points, at):
    """Совмещаем счётчик с границей среза. Пропуски не заполняем нулями и не экстраполируем."""
    i = bisect_left(points, (at,))
    if i == len(points):
        return None
    end, right = points[i]
    if end == at:
        return right
    if not i:
        return None
    start, left = points[i-1]
    if end-start > 300000:
        return None
    return left + round((right-left)*(at-start)/(end-start))


def receiver_capacity(snapshots, nodes, rates, origin, excluded, counters=None):
    """Доля входящего лимита, занятая новыми байтами файла. Учитываем и паузы до первых DATA."""
    previous = Counter()
    capacity = Counter()
    rows = []
    for row in snapshots:
        n = row["node"]
        if row["state"] == "author":
            continue
        info = nodes[n]
        t = float(row["time_s"])
        stop = min(t, info.get("rx_100_s", t))
        start = info.get("capacity_s", 0)
        if stop <= start:
            continue
        rate = info["down_Bps"]
        pos = start
        budget = 0
        reduced = False
        for at, new_rate in rates.get(n, []):
            change = (at - origin) / 1e6
            if change >= stop:
                break
            if change > pos:
                reduced |= rate < info["down_Bps"]
                budget += (change-pos)*rate
                pos = change
            rate = new_rate
        reduced |= rate < info["down_Bps"]
        budget += (stop-pos)*rate
        capacity[n] += budget
        received = int(row["received_bytes"])
        delta = received - previous[n]
        previous[n] = received
        info["capacity_s"] = stop
        info["useful_pct"] = round(100*received/capacity[n], 3)
        samples = counters.get(n, []) if counters else []
        first = ingress_at(samples, origin + round(start*1e6))
        last = ingress_at(samples, origin + round(stop*1e6))
        wire = last-first if first is not None and last is not None else None
        rows.append(dict(time_s=t, node=n, healthy=int(n not in excluded), start_s=start, stop_s=stop,
                         active_s=round(stop-start, 6), reduced=int(reduced), new_bytes=delta,
                         wire_bytes=wire, wire_pct=round(100*wire/budget, 3) if wire is not None else None,
                         budget_bytes=round(budget, 3), useful_pct=round(100*delta/budget, 3),
                         total_bytes=received, cumulative_pct=info["useful_pct"]))
    values = [nodes[n]["useful_pct"] for n in capacity if n not in excluded]
    summary = dict(excluded=sorted(excluded), healthy=len(values), mean_pct=round(sum(values)/len(values), 3) if values else None,
                   p10_pct=sorted(values)[(len(values)-1)//10] if values else None)
    return rows, summary


def progress_frame(time_s, size, received, excluded):
    """Распределение накопленных байтов в один момент. Состав получателей фиксирован на весь опыт."""
    values = sorted(n for node, n in received.items() if node not in excluded)
    if size <= 0 or any(not 0 <= n <= size for n in received.values()):
        raise ValueError(f"Недопустимый объём принятого файла в срезе {time_s} с")
    count = len(values)
    row = dict(time_s=time_s, size_bytes=size, recipients=count, zero=values.count(0), complete=values.count(size))
    if not count:
        return row
    # Ближайший ранг вверх, как в статистике CHECK. Медиана между двумя соседями при чётном числе узлов.
    low, high = values[(count-1)//10], values[(9*count-1)//10]
    middle, total = median(values), sum(values)
    row.update(min_bytes=values[0], p10_bytes=low, median_bytes=middle, mean_bytes=round(total/count, 3),
               p90_bytes=high, max_bytes=values[-1], mean_pct=round(100*total/(size*count), 3),
               spread_pp=round(100*(high-low)/size, 3), tail_pp=round(100*(middle-values[0])/size, 3),
               jain_rx=round(total**2/(count*sum(n*n for n in values)), 5) if total else None,
               slowest=" ".join(node for node, n in sorted(received.items()) if node not in excluded and n == values[0] and n < middle))
    return row


def timeline_stripes(directory, size, waiting=None):
    """К открытым запросам DATA добавляем кандидатов CHECK именно на границе среза."""
    checks, lengths = set(), {}
    with (directory / "attempts.csv").open() as source:
        for r in csv.DictReader(source):
            if r["kind"] == "check":
                checks.add(r["id"])
            if r.get("cursors"):
                block, length = int(r["block"]), int(r["end"])
                if length <= 0 or lengths.setdefault(block, length) != length:
                    raise ValueError(f"Несогласованный размер блока {block}")
    # В запросе полос end — полный размер блока, даже при докачке с середины.
    width = lengths.get(0, size)
    blocks = [min(width, size-offset) for offset in range(0, size, width)]
    if any(i < 0 or i >= len(blocks) or blocks[i] != length for i, length in lengths.items()):
        raise ValueError(f"Размеры блоков {lengths} расходятся с размером файла {size}")
    pending = defaultdict(list)
    with (directory / "flows.csv").open() as source:
        for r in csv.DictReader(source):
            if r["active"] != "1":
                continue
            check = r["id"] in checks
            if check:
                pending[r["time_s"], r["receiver"], r["block"]].append((int(r["mask"]), r["holder"]))
            if waiting is not None and not int(r["new_bytes"]):
                kind = "CHECK" if check else "DATA"
                waiting[float(r["time_s"]), r["receiver"]].append(
                    f"{kind} {r['holder']} {float(r['idle_s']):.3f} с ({r['phase']}, {r['id'][:8]})")
    stripes = []
    with (directory / "stripes.csv").open() as source:
        for t, node, block, lane, received, speed, current, last in csv_rows(source):
            i = int(lane)
            cycles, tail = divmod(blocks[int(block)], 8 * 4096)
            capacity = cycles * 4096 + min(4096, max(0, tail - i * 4096))
            if not 0 <= int(received) <= capacity:
                raise ValueError(f"RX за границей полосы {node} {block}/{lane} в {t} с")
            if capacity:
                peers = sorted({peer for mask, peer in pending.get((t, node, block), ()) if mask & (1 << i)})
                stripes.append([t, node, block, i, int(received), float(speed), current, last, capacity, " ".join(peers)])
    return blocks, stripes


def sequential_stripes(directory):
    """По одному счётчику можно восстановить смещения только при отсутствии дыр внутри полосы."""
    cursors = Counter()
    with (directory / "chunks.csv").open() as source:
        for r in csv.DictReader(source):
            if not r["lane"]:
                return False
            begin, end, lane = int(r["begin"]), int(r["end"]), int(r["lane"])
            key = r["receiver"], r["block"], lane
            pos = begin // 32768 * 4096 + begin % 4096
            if pos > cursors[key]:
                print("WARNING: пропуск внутри полосы, доступна только группировка по полосам", key, begin)
                return False
            cursors[key] = max(cursors[key], pos + end - begin)
    return True


def csv_rows(source):
    rows = csv.reader(source)
    next(rows)
    return rows


def receiver_action(row):
    """Запрос глазами получателя и момент ответа поставщика. Время и UUID связывают их с search.log."""
    event, peer = row["event"], row["peer"]
    if row["node"] != row["receiver"]:
        if event != "reply" or row["kind"] != "check":
            return ""
        detail = f"{row['node']} подготовил {row['reply']} available={row.get('available') or '?'}"
    elif event == "request":
        label = "CHECK" if row["kind"] == "check" else "REQ"
        detail = f"{label} → {peer} блок={row['block']} mask={row.get('mask') or '-'}"
    elif event == "probe":
        detail = f"проба {peer} {row['reason']} таймаут {row.get('timeout_ms') or '?'} мс"
    elif event == "queue":
        detail = f"очередь {peer} {row['decision']} seq={row.get('sent')}/{row.get('request_end')}"
    elif event == "offer":
        detail = f"{peer} → {row['decision']} ready={row.get('ready') or '0'} за {row.get('elapsed_ms') or '?'} мс"
    elif event == "cm_event":
        detail = f"{peer} " + {"0": "UP", "1": "DOWN"}.get(row.get("event_code"), "TIMEOUT")
    elif event == "handoff":
        detail = f"полоса {row['lane']} {row['via']} → {peer} {row['reason']}"
    elif event == "result" and row.get("kind") != "check":
        detail = f"DATA {peer} {row['result']}"
    elif event in ("cm_open", "cm_close", "first", "timeout", "slot_received", "wait", "ignored"):
        detail = " ".join(filter(None, (event, peer, row.get("reason") or row.get("decision"))))
    else:
        return ""
    if event in ("timeout", "wait") and row.get("retry_ms"):
        detail += f" повтор через {row['retry_ms']} мс"
    uid = row.get("id", "")[:8].strip("-")
    return f"{float(row['time_s']):.3f} {detail}" + (f" [{uid}]" if uid else "")


def search_load(rows, owner, stop, actions=None):
    """Пик уникальных получателей за (t-1с, t] и снимки ожидания на исходящих каналах."""
    events = defaultdict(list)
    waits = {}
    stop_us = round(stop*1e6)
    batches = set()
    advised = {}
    for r in rows:
        kind, peer, receiver = r["event"], r["peer"], r["receiver"]
        if actions is not None and float(r["time_s"]) <= stop:
            action = receiver_action(r)
            if action:
                actions[receiver].append((float(r["time_s"]), action, False))
        if kind == "grant":
            # В журнале grant пишет сам поставщик. Повторный совет ещё не означает выдачу DATA.
            t = round(float(r["time_s"])*1e6)
            mask = int(r.get("selected") or 0)
            if not receiver or t > stop_us or not mask or not int(r["check"]) or not int(r["mode"]):
                continue
            peer = r["node"]
            events["offer", peer].append((t, receiver))
            repeat = mask & int(r["used"])
            if repeat:
                events["repeat_offer", peer].append((t, receiver))
            window_us = 500000 if r["check"] == "2" else 200000
            overlap = 0
            for lane in range(8):
                bit = 1 << lane
                if not mask & bit:
                    continue
                key = peer, r["file"], r["block"], lane
                prev = advised.get(key)
                if prev and prev[1] != receiver and prev[2] == (repeat & bit) and 0 <= t - prev[0] < window_us:
                    overlap |= bit
                advised[key] = t, receiver, repeat & bit
            if overlap & repeat:
                events["overlap_offer", peer].append((t, receiver))
            if overlap & ~repeat:
                events["overlap_free", peer].append((t, receiver))
            continue
        if kind == "tx_wait":
            if float(r["time_s"]) > stop:
                continue
            pair = r["node"], peer
            w = waits.setdefault(pair, dict(supplier=pair[0], receiver=peer, samples=0, max_queue_ms=0,
                                            max_flight_ms=0, empty_samples=0, max_empty_queue_ms=0))
            age = int(r["queue_ms"])
            w["samples"] += 1
            w["max_queue_ms"] = max(w["max_queue_ms"], age)
            w["max_flight_ms"] = max(w["max_flight_ms"], int(r["flight_ms"]))
            # Возраст данных не равен длительности простоя. Учитываем состояние именно в момент снимка.
            if (age >= 1000 and int(r["queued"]) > 0 and r["waiter"] == "1" and r["link_q"] == "0" and
                    all(r[k] == "0" for k in ("inflight", "pair_blocked", "no_route", "remote_busy"))):
                w["empty_samples"] += 1
                w["max_empty_queue_ms"] = max(w["max_empty_queue_ms"], age)
            continue
        if kind == "request":
            kind = "check" if r["kind"] == "check" else "data_request"
        elif kind == "recommend":
            if not r.get("position"):
                continue  # Ответ без рекомендаций.
        elif kind == "catalog_request":
            # Один QUERY описан отдельной строкой для каждого блока.
            key = receiver, peer, r["id"]
            if key in batches:
                continue
            batches.add(key)
        elif kind not in ("cm_open", "first"):
            continue
        t = round(float(r["time_s"])*1e6)
        if peer and receiver and peer != receiver and t <= stop_us:
            if kind == "recommend":
                events["recommend_all", peer].append((t, receiver))
                if r["position"] != "1":
                    continue
            events[kind, peer].append((t, receiver))
    result, totals = [], {}
    for (kind, peer), samples in sorted(events.items()):
        counts, window = Counter(), deque()
        peak, at = 0, None
        for t, receiver in sorted(samples):
            window.append((t, receiver))
            counts[receiver] += 1
            while window[0][0] <= t-1000000:
                _, old = window.popleft()
                counts[old] -= 1
                if not counts[old]:
                    del counts[old]
            if len(counts) > peak:
                peak, at = len(counts), t/1e6
        result.append(dict(event=kind, supplier=peer, count=len(samples), receivers=len({n for _, n in samples}),
                           peak_1s=peak, peak_end_s=at))
        group = totals.setdefault(kind, dict(count=0, peak_1s=0, author_count=0, author_peak_1s=0))
        group["count"] += len(samples)
        if peak > group["peak_1s"]:
            group.update(peak_1s=peak, supplier=peer, peak_end_s=at)
        if peer == owner:
            group.update(author_count=len(samples), author_peak_1s=peak)
    return result, totals, [waits[key] for key in sorted(waits)]


def piece_spread(rows, blocks, recipients, stop):
    """По последовательным полосам разделяем выпуск новых частей и их распространение.
    Первое получение учитываем у любого узла, охват считаем только среди зачётных."""
    arrivals = defaultdict(dict)
    for r in rows:
        t = float(r["time_s"])
        if t > stop or not int(r["new_bytes"]):
            continue
        block, end = int(r["block"]), int(r["end"])
        # Докачка могла закончить часть несколькими порциями, последний хвост короче 4096.
        if end % 4096 and end != blocks[block]:
            continue
        arrivals[block, (end-1)//4096].setdefault(r["receiver"], t)
    result = []
    for block, size in enumerate(blocks):
        previous = [0.0]*8
        for part in range((size+4095)//4096):
            lane = part % 8
            seen = arrivals.get((block, part), {})
            first = min(seen, key=seen.get, default=None)
            at = seen.get(first)
            start = previous[lane]
            row = dict(block=block, lane=lane, part=part, first=first, first_s=at,
                       gap_s=round(at-start, 6) if at is not None and start is not None else None,
                       pending_s=round(stop-start, 6) if at is None and start is not None else None)
            previous[lane] = at
            times = sorted(t for node, t in seen.items() if node in recipients)
            row["received"] = len(times)
            for percent in (50, 90):
                need = (len(recipients)*percent+99)//100
                row[f"to_{percent}_s"] = round(times[need-1]-at, 6) if 0 < need <= len(times) else None
            result.append(row)
    stats = dict(parts=len(result), recipients=len(recipients), issued=len(arrivals))
    for key in ("gap_s", "pending_s"):
        stats["max_"+key] = max((r[key] for r in result if r[key] is not None), default=None)
    for percent in (50, 90):
        delays = [r[f"to_{percent}_s"] for r in result if r[f"to_{percent}_s"] is not None]
        stats[f"reached_{percent}"] = len(delays)
        stats[f"median_to_{percent}_s"] = round(median(delays), 6) if delays else None
    return result, stats


def lane_startup(rows, blocks, recipients, stop):
    """Старт полосы — первая принятая часть с новыми байтами. Незапущенные полосы остаются в знаменателе."""
    wanted = {(i, lane) for i, size in enumerate(blocks) for lane in range(min(8, (size+4095)//4096))}
    first = {node: {} for node in recipients}
    for r in rows:
        node, t = r["receiver"], float(r["time_s"])
        if node not in first or t > stop or r.get("lane") in (None, "") or not int(r["new_bytes"]):
            continue
        key = int(r["block"]), int(r["lane"])
        if key in wanted:
            first[node][key] = min(t, first[node].get(key, t))
    result = []
    for node, starts in sorted(first.items()):
        result.append(dict(node=node, expected=len(wanted), started=len(starts), first_s=min(starts.values(), default=None),
                           all_s=max(starts.values()) if starts and len(starts) == len(wanted) else None))
    complete = [r["all_s"] for r in result if r["all_s"] is not None]
    return result, dict(recipients=len(result), all_started=len(complete), median_all_s=median(complete) if complete else None,
                        last_all_s=max(complete) if complete and len(complete) == len(result) else None)


def relay_startup(chunks, search, recipients, excluded, stop):
    """Что видели другие участники до первой полезной отдачи каждого получателя."""
    peers = {node: dict(node=node, scored=int(node not in excluded), delivered=0,
                        checks=0, offers=0, opens=0, requests=0) for node in sorted(recipients)}
    for r in chunks:
        t, n = float(r["time_s"]), int(r["new_bytes"])
        if t > stop or not n:
            continue
        rx, tx = peers.get(r["receiver"]), peers.get(r["holder"])
        if rx and t < rx.get("first_rx_s", float("inf")):
            rx["first_rx_s"] = t
        if tx:
            tx["delivered"] += n
            if t < tx.get("first_tx_s", float("inf")):
                tx.update(first_tx_s=t, first_receiver=r["receiver"], first_id=r["id"])
    for r in search:
        p = peers.get(r["peer"])
        t, kind = float(r["time_s"]), r["event"]
        if not p or t > p.get("first_tx_s", stop):
            continue
        # Отметки относятся ко всем искателям. Только served_request_s связан
        # по UUID с тем соседом, который первым действительно принял данные.
        if kind == "candidate":
            p.setdefault("known_s", t)
            if int(r.get("hint_mask") or 0):
                p.setdefault("hint_s", t)
        elif kind == "offer" and int(r.get("ready") or 0):
            p["offers"] += 1
            p.setdefault("offer_s", t)
        elif kind == "cm_open":
            p["opens"] += 1
            p.setdefault("open_s", t)
        elif kind == "cm_event" and r["event_code"] == "0":
            p.setdefault("up_s", t)
        elif kind == "request":
            if r["kind"] == "check":
                p["checks"] += 1
                p.setdefault("check_s", t)
            else:
                p["requests"] += 1
                p.setdefault("request_s", t)
                if r["id"] == p.get("first_id"):
                    p["served_request_s"] = t
    for p in peers.values():
        if "first_rx_s" in p and "first_tx_s" in p and p["first_tx_s"] >= p["first_rx_s"]:
            p["rx_to_tx_s"] = round(p["first_tx_s"] - p["first_rx_s"], 6)
    scored = [p for p in peers.values() if p["scored"]]
    delays = [p["rx_to_tx_s"] for p in scored if "rx_to_tx_s" in p]
    return list(peers.values()), dict(recipients=len(scored), active=sum(bool(p["delivered"]) for p in scored),
                                      median_rx_to_tx_s=median(delays) if delays else None)


def relay_balance(snapshots, stripes, excluded, sequential=False):
    """Сопоставить полезную отдачу и приём за срез с состоянием свободных полос в конце среза."""
    owner = next((row[1] for row in snapshots if row[7] == "author"), None)
    positions, unfinished, suppliers = defaultdict(dict), defaultdict(list), defaultdict(set)
    for t, node, block, lane, received, speed, current, last, capacity, probes in stripes:
        positions[t, block, lane][node] = received
        if current:
            suppliers[t, node].add(current)
        if received < capacity:
            unfinished[t, node].append((block, lane, received, capacity, current, probes))
    # В последовательной полосе максимум префиксов равен их объединению.
    # Учитываем всех соседей, включая получателей вне зачёта. У автора файл был изначально.
    furthest = {key: max(peers.values()) for key, peers in positions.items()}
    circulating = Counter()
    for (t, block, lane), length in furthest.items():
        circulating[t] += length
    rows, totals = [], Counter()
    previous = 0
    for t, group in groupby(snapshots, key=lambda row: row[0]):
        seconds = float(t)-previous
        previous = float(t)
        for _, node, received, size, rx, tx, _, state, sources, waiting, *_ in group:
            if state == "author" or int(received) == int(size):
                continue
            free, available, checking, outside = [], [], [], []
            holders = suppliers[t, node]
            at_supplier = upstream = 0
            for block, lane, pos, capacity, current, probes in unfinished[t, node]:
                peers = positions[t, block, lane]
                high = furthest[t, block, lane]
                if current:
                    ahead = high-pos if current == owner else max(0, peers.get(current, 0)-pos)
                    at_supplier += ahead
                    upstream += high-pos-ahead
                    continue
                label = f"{block}/{lane}"
                free.append(label)
                if probes:
                    checking.append(label)
                need = min(capacity, pos+4096)
                if high >= need:
                    available.append(label)
                    if not any(peers.get(h, 0) >= need for h in holders):
                        outside.append(label)
            # Учитываем только значимые объёмы. Состояние очереди и доступность слотов
            # других узлов из карты неизвестны, поэтому это признак для диагностики.
            imbalance = float(tx) >= max(4096, 2*float(rx))
            scored = node not in excluded
            if scored and imbalance:
                totals["tx_twice_rx_s"] += seconds
                if free:
                    totals["with_free_lanes_s"] += seconds
                if available:
                    totals["with_peer_data_s"] += seconds
            rows.append(dict(time_s=t, node=node, scored=int(scored), rx_Bps=rx, delivered_Bps=tx, tx_twice_rx=int(imbalance),
                             free=" ".join(free), checking=" ".join(checking), peer_data=" ".join(available),
                             suppliers=" ".join(sorted(holders)), outside=" ".join(outside), sources=sources, waiting=waiting))
            if sequential:
                # Блок без единого запроса ещё не представлен в stripes.csv и тоже свободен.
                unassigned = circulating[t] - int(received) - at_supplier - upstream
                if unassigned < 0 or circulating[t] > int(size):
                    raise ValueError(f"Несогласованные объёмы полос {node} в {t} с")
                rows[-1].update(circulating_bytes=circulating[t], unassigned_bytes=unassigned,
                                supplier_bytes=at_supplier, upstream_bytes=upstream)
    return rows, {key: round(totals[key], 6) for key in ("tx_twice_rx_s", "with_free_lanes_s", "with_peer_data_s")}


def add_probe_paths(directory, actions, stop):
    """Показываем попытки отправки CHECK и ответа. Удлиняем путь только через подтверждённый RX посредника."""
    if not (directory / "probe_routes.csv").is_file() or not (directory / "route_events.csv").is_file():
        return
    with (directory / "probe_routes.csv").open() as source:
        receivers = {r["id"]: r["receiver"] for r in csv.DictReader(source)}
    paths = {}
    with (directory / "route_events.csv").open() as source:
        for r in csv.DictReader(source):
            uid, leg, stage = r.get("id"), r.get("leg"), r["stage"]
            if uid not in receivers or leg not in ("check", "reply") or stage not in ("tx", "rx") or not r.get("depth"):
                continue
            at = float(r["time_s"])
            if at > stop:
                continue
            key = uid, leg, r["epoch"], r["seq"]
            node, peer, depth = r["node"], r["peer"], int(r["depth"])
            path, arrived = paths.pop(key, ([], False))
            if stage == "rx":
                if not arrived and len(path) == depth+1 and path[-2:] == [peer, node]:
                    paths[key] = path, True
                continue
            # Первая передача и каждый повтор с depth=1 начинают независимый путь.
            if depth == 1:
                path = [node]
            elif not arrived or len(path) != depth or path[-1] != node:
                continue
            loop = peer in path
            path.append(peer)
            if not loop:
                paths[key] = path, False
            label = "CHECK" if leg == "check" else "ответ"
            note = " · возврат к пройденному узлу" if loop else ""
            message = f"{at:.3f} {label} TX {' → '.join(path)}{note} [{uid[:8]}]"
            actions[receivers[uid]].append((at, message, loop))


def add_pending_connections(directory, times, waits_at_end):
    """От открытия conn_mgr до первого UP или закрытия. Даже если поиск уже получил ответ на CHECK."""
    path = directory / "cm_candidates.csv"
    if not path.is_file():
        return
    with path.open() as source:
        for r in csv.DictReader(source):
            start = float(r["time_s"])
            end = min((round(start+float(r[k])/1000, 6) for k in ("up_ms", "close_ms") if r.get(k)), default=float("inf"))
            for t in times[bisect_left(times, start):bisect_left(times, end)]:
                waits_at_end[t, r["receiver"]].append(f"conn_mgr {r['supplier']} {t-start:.3f} с")


def ingress_diagnostics(directory, snapshots, balance, pauses, actions, waits_at_end):
    """Один и тот же интервал на карте и в журнале. Состояние полос берём на его правой границе."""
    data = {}
    with (directory / "capacity.csv").open() as source:
        for r in csv.DictReader(source):
            data[float(r["time_s"]), r["node"]] = r
    relay = {(float(r["time_s"]), r["node"]): r for r in balance}
    add_probe_paths(directory, actions, float(snapshots[-1][0]))
    add_pending_connections(directory, sorted({time for time, _ in data}), waits_at_end)
    pending = {n: deque(sorted(events, key=lambda e: e[0])) for n, events in actions.items()}
    points, intervals = [], []
    with (directory / "rx_low.log").open("w", encoding="utf-8") as log:
        print("Вход eth0 < 80% лимита или при занятом входе новые данные < 30%. Время от первого запроса.", file=log)
        print("Скорости в Б/с, объёмы в байтах. TX — передача в ETCP. В скобках после события — начало UUID.", file=log)
        for time, node, _, _, _, _, _, state, sources, waiting, *_ in snapshots:
            key = float(time), node
            r = data.get(key)
            if state == "author" or not r:
                continue
            active = float(r["active_s"])
            stop = float(r.get("stop_s", time))
            start = float(r.get("start_s", stop-active))
            wire = float(r["wire_pct"]) if r.get("wire_pct") else None
            useful = float(r["useful_pct"])
            if any(begin < stop and end > start for begin, end in pauses.get(node, [])):
                status = "paused"
            elif r.get("reduced") == "1":
                status = "reduced"
            elif active < .25:
                status = "short"
            elif wire is None:
                status = "unknown"
            elif wire < 80:
                status = "critical" if wire < 30 else "low"
            else:
                status = "busy" if useful < 30 else "ok"
            messages = []
            returns = 0
            queue = pending.get(node)
            while queue and queue[0][0] <= stop:
                at, message, loop = queue.popleft()
                if at >= start:
                    messages.append(message)
                    returns += int(loop)
            limit = float(r["budget_bytes"]) / active
            outstanding = " · ".join(waits_at_end.get(key, ()))
            points.append([time, node, wire, useful, status, round(limit), start, stop, int(r["new_bytes"]), messages, outstanding, returns])
            b = relay.get(key, {})
            facts = {k: b.get(k, "") for k in ("free", "checking", "peer_data", "suppliers",
                                               "unassigned_bytes", "supplier_bytes", "upstream_bytes")}
            intervals.append(dict(r, status=status, sources=sources, waiting=waiting, outstanding=outstanding, route_returns=returns,
                                  **facts, actions=" | ".join(messages)))
            if status in ("low", "critical", "busy"):
                print(f"{start:.3f}–{stop:.3f} {node} {status} eth0={wire:.1f}% file={useful:.1f}% "
                      f"new={r['new_bytes']} limit_Bps={limit:.0f} sources_Bps=[{sources}] waiting=[{waiting}] "
                      f"free=[{facts['free']}] checking=[{facts['checking']}] peer_data=[{facts['peer_data']}] "
                      f"unassigned={facts['unassigned_bytes']} at_supplier={facts['supplier_bytes']} "
                      f"upstream={facts['upstream_bytes']} route_returns={returns}", file=log)
                for message in messages:
                    print("   ", message, file=log)
                if outstanding:
                    print("    В ожидании", outstanding, file=log)
    write_csv(directory / "rx_intervals.csv", intervals)
    return points


def write_progress(directory, summary, pauses=None):
    """Строим график и сводку из одних срезов. Для повторного расчёта не нужны БД или журналы узлов."""
    score = summary.get("score")
    excluded = sorted(score["excluded"]) if score else []
    with (directory / "snapshots.csv").open() as source:
        snapshots = list(csv_rows(source))
    if not snapshots:
        raise ValueError("Нет срезов приёма для анализа распределения")
    frames, matrix = [], []
    delivered = Counter()
    size = int(snapshots[0][3])
    previous = {}
    owner = next((row[1] for row in snapshots if row[7] == "author"), None)
    for time, group in groupby(snapshots, key=lambda row: row[0]):
        seconds = float(time) - (frames[-1]["time_s"] if frames else 0)
        if not 0 < seconds <= 1:
            raise ValueError(f"Неверный интервал среза в {time} с")
        received = {}
        active = 0
        author = False
        for row in group:
            node, n = row[1], int(row[2])
            # Срез не длиннее секунды. При точности 0,01 Б/с ошибка меньше половины байта
            # даже в последнем неполном интервале. Считаем только новые байты у получателя.
            sent = round(float(row[5])*seconds)
            if sent < 0:
                raise ValueError(f"Отрицательная отдача {node} в {time} с")
            delivered[node] += sent
            row.append(delivered[node])
            if row[7] == "author":
                if author or node != owner or n != size or int(row[3]) != size:
                    raise ValueError(f"Несогласованный срез автора {node} в {time} с")
                author = True
                continue
            if node == owner or node in received or n < previous.get(node, 0) or int(row[3]) != size:
                raise ValueError(f"Несогласованный срез приёма {node} в {time} с")
            received[node] = n
            if sent and node not in excluded:
                active += 1
        if not author or not received or (previous and previous.keys() != received.keys()):
            raise ValueError(f"Неполный срез состава узлов в {time} с")
        if score and (not set(excluded) <= received.keys() or len(received) != score["recipients"] + len(excluded)):
            raise ValueError(f"Состав получателей расходится с зачётом в {time} с")
        frame = progress_frame(float(time), size, received, excluded)
        tx = [delivered[node] for node in received if node not in excluded]
        frame.update(tx_active=active, tx_zero=tx.count(0), author_bytes=delivered[owner],
                     jain_tx=round(sum(tx)**2/(len(tx)*sum(n*n for n in tx)), 5) if any(tx) else None)
        frames.append(frame)
        matrix.append(dict(frame, excluded=" ".join(excluded), **{node+"_bytes": n for node, n in received.items()},
                           **{node+"_tx_bytes": n for node, n in delivered.items()}))
        previous = received
    waits_at_end = defaultdict(list) if (directory / "capacity.csv").is_file() else None
    blocks, stripes = timeline_stripes(directory, size, waits_at_end)
    sequential = bool(stripes) and sequential_stripes(directory)
    balance = []
    backlog = []
    if stripes:
        balance, summary["relay_balance"] = relay_balance(snapshots, stripes, excluded, sequential)
        write_csv(directory / "relay_balance.csv", balance)
        print("MEDIA relay balance", summary["relay_balance"])
    if sequential:
        amounts = defaultdict(Counter)
        keys = ("unassigned_bytes", "supplier_bytes", "upstream_bytes")
        for r in balance:
            backlog.append([r["time_s"], r["node"], *(r[k] for k in keys)])
            sums = amounts[float(r["time_s"])]
            sums["circulating_bytes"] = r["circulating_bytes"]
            if r["scored"]:
                for k in keys:
                    sums[k] += r[k]
        for frame, row in zip(frames, matrix):
            sums = amounts[frame["time_s"]]
            # Без незавершённых получателей все части уже доставлены.
            frame["circulating_bytes"] = sums.get("circulating_bytes", size)
            if frame["recipients"]:
                frame.update({"mean_"+k: round(sums[k]/frame["recipients"], 3) for k in keys})
            row.update(frame)
    write_csv(directory / "progress.csv", matrix)
    result = dict(excluded=excluded, score_available=bool(score), incomplete_rx=summary.get("incomplete_rx", []), last=frames[-1])
    if summary.get("planner", {}).get("coordinator"):
        result["coordinator"] = summary["planner"]["coordinator"]
    result["pauses"] = pauses if pauses is not None else summary.get("progress", {}).get("pauses", {})
    if frames[-1]["recipients"]:
        result["widest"] = max(frames, key=lambda r: r["spread_pp"])
        result["largest_lag"] = max(frames, key=lambda r: r["tail_pp"])
    summary["progress"] = result
    print("MEDIA progress", result["last"])
    if "largest_lag" in result:
        print("MEDIA largest lag", result["largest_lag"])
    template = Path(__file__).with_name("media_timeline.html").read_text(encoding="utf-8")
    actions = defaultdict(list) if waits_at_end is not None else None
    if (directory / "search.csv").is_file():
        with (directory / "search.csv").open() as source:
            loads, summary["search_load"], waits = search_load(csv.DictReader(source), owner, frames[-1]["time_s"], actions)
        write_csv(directory / "fanout.csv", loads)
        write_csv(directory / "tx_waits.csv", waits)
        summary["tx_waits"] = dict(samples=sum(w["samples"] for w in waits), pairs=len(waits),
                                   empty_samples=sum(w["empty_samples"] for w in waits),
                                   empty_pairs=sum(bool(w["empty_samples"]) for w in waits),
                                   max_empty_queue_ms=max((w["max_empty_queue_ms"] for w in waits), default=0))
        if (directory / "chunks.csv").is_file():
            with (directory / "chunks.csv").open() as chunks, (directory / "search.csv").open() as search:
                notices, summary["slot_notices"] = slot_notices(csv.DictReader(search), csv.DictReader(chunks), frames[-1]["time_s"])
                if notices:
                    write_csv(directory / "slot_notices.csv", notices)
            with (directory / "chunks.csv").open() as chunks, (directory / "search.csv").open() as search:
                relays, summary["relay_startup"] = relay_startup(csv.DictReader(chunks), csv.DictReader(search),
                                                                previous, excluded, frames[-1]["time_s"])
            write_csv(directory / "relay_startup.csv", relays)
            print("MEDIA relay startup", summary["relay_startup"])
    if stripes and (directory / "chunks.csv").is_file():
        recipients = previous.keys()-set(excluded)
        with (directory / "chunks.csv").open() as source:
            starts, summary["lane_startup"] = lane_startup(csv.DictReader(source), blocks, recipients, frames[-1]["time_s"])
            if sequential:
                source.seek(0)
                spread, summary["piece_spread"] = piece_spread(csv.DictReader(source), blocks, recipients, frames[-1]["time_s"])
                write_csv(directory / "piece_spread.csv", spread)
                print("MEDIA piece spread", summary["piece_spread"])
        write_csv(directory / "lane_startup.csv", starts)
        print("MEDIA lane startup", summary["lane_startup"])
    with (directory / "probes.csv").open() as source:
        probes = list(csv.DictReader(source))
    with (directory / "tx_samples.csv").open() as source:
        samples = list(csv.DictReader(source))
    gaps = [[r["time_s"], r["node"], r["peer_data"]] for r in balance if r["tx_twice_rx"] and r["peer_data"]]
    ingress = ingress_diagnostics(directory, snapshots, balance, result["pauses"], actions, waits_at_end) if actions is not None else []
    if ingress:
        result["ingress"] = dict(Counter(point[4] for point in ingress))
        print("MEDIA ingress", result["ingress"], directory / "rx_low.log")
    for label, records in (("INGRESS", ingress), ("GAPS", gaps), ("BACKLOG", backlog), ("PROBES", probes), ("SAMPLES", samples),
                           ("STRIPES", stripes), ("SNAPSHOTS", snapshots),
                           ("BLOCKS", blocks), ("SEQUENTIAL", sequential), ("PROGRESS", frames), ("METRICS", result)):
        template = template.replace("/*" + label + "*/", json.dumps(records, separators=(",", ":")).replace("<", r"\u003c"))
    timeline = directory / "timeline.html"
    timeline.write_text(template, encoding="utf-8")
    print("MEDIA timeline", timeline.resolve(), flush=True)
    if not (directory / "search.log").exists() and (directory / "search.csv").is_file():
        with (directory / "search.csv").open() as source:
            write_search_log(directory, csv.DictReader(source))
        print("MEDIA восстановлен search.log из search.csv", directory.resolve())


def allocation_metrics(requests, events):
    """Первая попытка на блок, повторный выбор и число одновременных поставщиков."""
    initial = {}
    repeats = []
    for row in requests:
        if row["kind"] not in ("primary", "extra"):
            continue
        key = row["receiver"], row["file"], row["block"]
        if key in initial:
            repeats.append(row)
        else:
            initial[key] = row
    assigned = [e for e in events if e["event"] == "assigned"]
    redirects = [r for r in initial.values() if r["result"] == "redirect"]
    return dict(initial=len(initial), initial_redirects=len(redirects),
                redirected_with_room=sum(int(r["active"]) < int(r["slot_limit"]) for r in redirects
                                         if "active" in r and "slot_limit" in r),
                repeated_primary_rates=dict(Counter("measured" if int(r["rate"]) else "unknown"
                                                   for r in repeats if r["kind"] == "primary" and "rate" in r)),
                reused=sum(e["reuse"] == "1" for e in assigned),
                peak_suppliers_at_assignment=max((int(e["suppliers"]) for e in assigned), default=0))


def search_metrics(summary, requests, nodes, settings, search):
    """Отдельный учёт служебных запросов, маршрутов и задержки запуска DATA."""
    checks = [r for r in requests if r["kind"] == "check"]
    summary["stripe_checks"] = len(checks)
    summary["check_timeouts"] = dict(Counter(r["stall_stage"] for r in checks if "stall_stage" in r))
    routes = defaultdict(list)
    for r in checks:
        routes[r.get("hops", "unknown")].append(r)
    summary["checks_by_hops"] = {
        hops: dict(requests=len(rows), results=dict(Counter(r["result"] for r in rows)),
                   timeouts=dict(Counter(r["stall_stage"] for r in rows if "stall_stage" in r)))
        for hops, rows in routes.items()
    }
    # Границы считаем по журналу получателя. Пропущенный конец не продлеваем до конца опыта.
    changes = {}
    for r in checks:
        end = r.get("result_us", r.get("drop_us"))
        if end is None or end <= r["request_us"]:
            continue
        events = changes.setdefault((r["receiver"], r["file"]), [])
        events.extend(((r["request_us"], 1), (end, -1)))
    peak = 0
    for events in changes.values():
        active = 0
        for _, change in sorted(events):
            active += change
            peak = max(active, peak)
    # От первого запроса до первых принятых данных, включая все перенаправления.
    starts, first = {}, {}
    for r in requests:
        key = (r["receiver"], r["file"])
        starts.setdefault(key, r["request_us"])
        if "first_us" in r:
            first[key] = min(first.get(key, r["first_us"]), r["first_us"])
    delays = sorted((t-starts[key])/1000 for key, t in first.items())
    for (node, file_id), t in first.items():
        nodes[node]["search_to_first_ms"] = (t-starts[node, file_id])/1000
    for r in requests:
        node = r["receiver"]
        end = first.get((node, r["file"]))
        if end is None or r.get("result_us", end) >= end:
            continue
        if r["result"] == "redirect":
            nodes[node]["redirects_before_data"] = nodes[node].get("redirects_before_data", 0) + 1
        if r["kind"] == "check" and r["result"] == "stall":
            nodes[node]["check_timeouts_before_data"] = nodes[node].get("check_timeouts_before_data", 0) + 1
    summary["search"] = dict(settings, peak_per_file=peak,
                             replies=sum(r["result"] == "checked" for r in checks),
                             busy=sum(r.get("available") == "0" and r["result"] == "checked" for r in checks),
                             new_candidates=sum(int(r.get("added", 0)) for r in checks),
                             data_bytes=sum(int(r.get("sent", 0)) for r in checks),
                             max_depth=max((int(r.get("depth", 0)) for r in checks), default=0))
    # CHECK, повторная оценка REQ и перенос — разные события. Объём до старой границы
    # включает ещё не дошедшие пакеты. Фактические повторы считает first_copy.
    moves = [e for e in search if e["event"].startswith("seed_")]
    if moves:
        counts = Counter(e["event"] for e in moves)
        summary["seed_moves"] = dict(
            lag=counts["seed_lag"], invitations=counts["seed_invite"], reports=counts["seed_report"],
            cancel_invitations=sum(e["event"] == "seed_invite" and e.get("reason") == "cancel" for e in moves),
            path_checks=sum(e["event"] == "probe" and e.get("reason") == "piece_path" for e in search),
            checks=dict(Counter(e["decision"] for e in moves if e["event"] == "seed_check")),
            paused=counts["seed_pause"], committed=counts["seed_commit"], rolled_back=counts["seed_rollback"],
            continued=counts["seed_continue"],
            catchup_bytes=sum(int(e["repeat_bytes"]) for e in moves if e["event"] == "seed_commit"))
    replies = {e["id"]: e["decision"] for e in search if e["event"] == "offer" and e.get("id") and e.get("decision")}
    for reason in ("piece_path", "progress", "stalled_lane", "cm_refresh"):
        results = Counter(replies.get(e["id"], "no_reply") for e in search
                          if e["event"] == "probe" and e.get("reason") == reason and e.get("id"))
        if results:
            summary["search"][reason] = dict(results)
    skipped = Counter(e["decision"] for e in search if e["event"] == "cm_refresh" and e.get("decision"))
    if skipped:
        summary["search"]["cm_refresh_skipped"] = dict(skipped)
    full = [e for e in search if e["event"] == "probe" and e.get("full") == "1"]
    if full:
        external = [e for e in full if e["existing"] == "0" and e.get("initial") != "1"]
        summary["search"].update(checks_at_limit=len(full), external_after_start=len(external),
                                 without_replacement=sum(e["replaceable"] == "0" for e in external))
    if delays:
        summary["search"].update(first_data_count=len(delays), first_data_median_ms=median(delays),
                                 first_data_p95_ms=delays[(95*len(delays)-1)//100])


def disruption_lanes(changes, requests, chunks, restarts):
    """На момент сбоя найдём назначенные полосы и первые полезные байты от замены."""
    origin = requests[0]["request_us"]
    requests_by_id = {r["id"]: r for r in requests}
    result = []
    for holder, events in changes.items():
        for at, action in events:
            if action not in ("freeze", "offline", "kill", "throttled"):
                continue
            affected = {}
            for r in requests:
                if r["holder"] != holder or not r.get("cursors") or r.get("kind") == "check":
                    continue
                if r["request_us"] > at or min(r.get("drop_us", at+1), r.get("result_us", at+1)) <= at:
                    continue
                dst = r["receiver"]
                if r["request_us"] < restarts.get(dst, 0) <= at:
                    continue
                for lane, pos in enumerate(map(int, r["cursors"].split(","))):
                    offset = (pos // 4096 * 8 + lane)*4096 + pos % 4096
                    if offset < int(r["end"]) and mask_at(r, at) & (1 << lane):
                        affected[dst, r["file"], r["block"], lane] = dict(
                            time_s=(at-origin)/1e6, event=action, holder=holder, receiver=dst, block=r["block"],
                            lane=lane, id=r["id"], next_request_ms=None, next_holder=None, recovery_ms=None, replacement=None)
            if not affected:
                continue
            for r in requests:
                if r["request_us"] <= at or r["holder"] == holder or r.get("kind") == "check":
                    continue
                for lane in range(8):
                    row = affected.get((r["receiver"], r["file"], r["block"], lane))
                    if row and row["next_holder"] is None and int(r["mask"]) & (1 << lane):
                        row.update(next_request_ms=(r["request_us"]-at)/1000, next_holder=r["holder"])
            for t, uid, begin, end in chunks:
                r = requests_by_id[uid]
                lane = begin // 4096 % 8
                key = r["receiver"], r["file"], r["block"], lane
                row = affected.get(key)
                if not row:
                    continue
                if t <= at and uid == row["id"] and (end >= int(r["end"]) or (begin // 4096 + 8)*4096 >= int(r["end"])):
                    del affected[key]
                elif t > at and r["holder"] != holder and row["replacement"] is None:
                    row.update(recovery_ms=(t-at)/1000, replacement=r["holder"])
            result.extend(affected.values())
    return result


def branch_progress(lanes, paths):
    """По первым RX отделяем ожидание выхода части из медленной ветви от задержки её распространения."""
    for row in lanes:
        at, target, lane = row["time_s"], row["receiver"], row["lane"]
        block = int(row["block"])
        last = next((p for p in reversed(paths) if p["time_s"] <= at and p["receiver"] == target
                     and p["block"] == block and p["lane"] == lane), None)
        part = last["part"] + 8 if last else lane
        row.update(next_part=part, outside_ms=None, first_node=None, next_data_ms=None, via=None, gap_ms=None, path=None)
        for p in paths:
            if p["block"] != block or p["part"] != part:
                continue
            t = p["time_s"]
            if row["outside_ms"] is None and p["receiver"] != row["holder"]:
                row.update(first_node=p["receiver"], outside_ms=round(max(0, t-at)*1000, 3))
            if p["receiver"] == target:
                row.update(next_data_ms=round((t-at)*1000, 3), via=p["holder"], path=p["path"],
                           gap_ms=round((t-last["time_s"])*1000, 3) if last else None)
                break


def scenario_pauses(events, start, stop):
    """Объединение остановок процесса и интерфейса в интервале [start, stop)."""
    down = set()
    for at, action in events:
        if at >= stop:
            break
        if not down:
            since = max(at, start)
        if action in ("offline", "freeze", "kill"):
            down.add(action)
        elif action == "online":
            down.discard("offline")
        elif action == "resume":
            down.discard("freeze")
        elif action == "started":
            down.difference_update(("kill", "freeze"))
        if not down and at > since:
            yield since, at
    if down:
        yield since, stop


def delivery_score(nodes, owner, changes, start, stop):
    """Отдельный зачёт времени. Сценарный простой считаем только до проверки файла."""
    threshold_us = 5_000_000
    excluded, pending, times = {}, [], []
    for name, row in nodes.items():
        if name == owner:
            continue
        end = start + round(row["verified_s"] * 1e6) if "verified_s" in row else stop
        pauses = scenario_pauses(changes.get(name, []), start, end)
        longest = max((until - since for since, until in pauses), default=0)
        row["scenario_pause_s"] = longest / 1e6
        row["scored"] = longest < threshold_us
        if not row["scored"]:
            excluded[name] = dict(pause_s=longest / 1e6, verified_s=row.get("verified_s"))
        elif "verified_s" in row:
            times.append(row["verified_s"])
        else:
            pending.append(name)
    return dict(pause_threshold_s=threshold_us / 1e6, excluded=excluded, pending=pending,
                recipients=len(times) + len(pending), verified=len(times),
                verified_median_s=median(times) if times else None,
                completion_s=max(times) if times and not pending else None)


def startup_times(attempts, packets, chunks, samples, owner, start, stop):
    """Миллисекунды от запуска загрузки. TX означает постановку в router, ACK виден только в периодическом срезе."""
    def first(times):
        t = min((t for t in times if start <= t <= stop), default=None)
        return (t - start) / 1000 if t is not None else None

    def enqueued(author):
        for event, t, uid, *_ in packets:
            holder = attempts.get(uid, {}).get("holder")
            if event == "tx" and holder and (holder == owner) == author:
                yield t

    return dict(author_first_enqueue_ms=first(enqueued(True)),
                author_first_ack_sample_ms=first(int(r["t"]) for r in samples if r["node"] == owner and int(r.get("ack", 0))),
                first_accepted_ms=first(t for t, *_ in chunks),
                relay_first_enqueue_ms=first(enqueued(False)))


def source_coverage(attempts, packets, chunks, owner, origin, stop):
    """Накопительные срезы с первого запроса. Для каждого байта файла считаем только первое появление в сети."""
    events = [(t, uid, begin, end, True) for event, t, uid, begin, end, *_ in packets
              if event == "tx" and t <= stop and attempts.get(uid, {}).get("holder") == owner]
    events.extend((t, uid, begin, end, False) for t, uid, begin, end in chunks if t <= stop)
    pending = deque(sorted(events))
    ranges = defaultdict(list)
    enqueued = [0] * 8
    seeded = [0] * 8
    accepted = [0] * 8
    direct_rx = relay_rx = 0
    rows, lanes = [], []
    at = origin
    while at < stop:
        at = min(at + 1000000, stop)
        while pending and pending[0][0] <= at:
            _, uid, begin, end, tx = pending.popleft()
            req = attempts.get(uid, {})
            if "block" not in req:
                continue
            if not tx:
                if req["holder"] == owner:
                    direct_rx += end - begin
                else:
                    relay_rx += end - begin
            # Один DATA может пересечь границу двух полос, в том числе 7 и 0.
            seen = ranges[tx, req.get("file"), req["block"]]
            while begin < end:
                lane = begin // 4096 % 8
                limit = min(end, (begin // 4096 + 1) * 4096)
                new = add_range(seen, begin, limit)
                if tx:
                    enqueued[lane] += limit - begin
                    seeded[lane] += new
                else:
                    accepted[lane] += new
                begin = limit
        elapsed = (at - origin) / 1e6
        for lane in range(8):
            lanes.append(dict(time_s=elapsed, lane=lane, author_enqueued_bytes=enqueued[lane],
                              author_unique_bytes=seeded[lane], recipients_unique_bytes=accepted[lane]))
        rows.append(dict(time_s=elapsed, author_enqueued_bytes=sum(enqueued), author_unique_bytes=sum(seeded),
                         recipients_unique_bytes=sum(accepted), from_author_bytes=direct_rx, from_relays_bytes=relay_rx))
    return rows, lanes


def seed_continuations(attempts, chunks, search, origin, stop):
    """Когда прежний получатель впервые перешёл границу очереди автора и от кого пришла эта часть."""
    moves = [e for e in search if e["event"].startswith("seed_") and int(e["t"]) <= stop]
    pauses = {e["id"]: e for e in moves if e["event"] == "seed_pause"}
    links = {e["incoming_id"]: e["id"] for e in moves if e["event"] == "seed_link"}
    times = defaultdict(dict)
    for e in sorted(moves, key=lambda e: int(e["t"])):
        if e["event"] in ("seed_ready", "seed_grant", "seed_offer"):
            times[e["id"]].setdefault(e["event"], int(e["t"]))
    rows = []
    for e in sorted(moves, key=lambda e: int(e["t"])):
        if e["event"] not in ("seed_commit", "seed_continue") or e["id"] not in pauses:
            continue
        pause = pauses[e["id"]]
        previous = pause["previous_id"]
        old = attempts.get(previous, {})
        new = attempts.get(e["id"], {})
        link = links.get(e["id"])
        lane = int(e["mask"]).bit_length()-1
        frontier = int(pause["frontier"])
        # Обычный DATA в MD_EVENT rx уже разделён на принятые части. Поздние дубли идут отдельным событием.
        before, after, via = None, None, None
        arrivals = []
        for at, uid, begin, end in chunks:
            req = attempts.get(uid, {})
            if at > stop or begin//4096 % 8 != lane or not old or req.get("receiver") != old.get("receiver"):
                continue
            if req.get("file") != old.get("file") or req.get("block") != old.get("block"):
                continue
            pos = begin//32768*4096 + begin%4096
            arrivals.append(at)
            if pos + end-begin == frontier and (before is None or at < before):
                before = at
            if pos == frontier and (after is None or at < after):
                after, via = at, uid
        # elapsed_ms окна загрузки отсчитывается заново при подтверждении резерва.
        # Для полных интервалов используем монотонные отметки самих событий.
        def sec(t):
            return (int(t)-origin)/1e6 if t is not None and int(t) <= stop else None
        request = attempts.get(link, {})
        route = "pending" if after is None else "direct" if via == link else "other"
        commit = int(e["t"]) if e["event"] == "seed_commit" else None
        # У старого узла могла быть дыра ещё до границы очереди. Включаем интервал,
        # пересекающий начало переноса. Незаконченные ожидания считаем отдельно.
        arrivals.sort()
        gaps = [(b-a)/1e6 for a, b in zip(arrivals, arrivals[1:]) if int(pause["t"]) <= b <= (after or stop)]
        rows.append(dict(previous=old.get("receiver"), replacement=new.get("receiver"), block=old.get("block"),
                         lane=lane, frontier=frontier, pause_s=sec(pause["t"]), commit_s=sec(commit),
                         previous_closed_s=sec(e["t"]) if commit is None else None,
                         ready_s=sec(times[link].get("seed_ready")), offer_s=sec(times[link].get("seed_offer")),
                         request_s=sec(request.get("request_us")), grant_s=sec(times[link].get("seed_grant")),
                         granted_s=sec(request.get("granted_us")), confirm_s=sec(request.get("confirm_us")),
                         start_s=sec(request.get("start_us")), last_s=sec(before), next_s=sec(after),
                         after_commit_s=(after-commit)/1e6 if after is not None and commit is not None else None,
                         gap_s=(after-before)/1e6 if before is not None and after is not None else None,
                         longest_gap_s=max(gaps, default=None),
                         pending_s=(stop-max(int(pause["t"]), max(arrivals, default=0)))/1e6 if after is None else None,
                         via=attempts.get(via, {}).get("holder"), outcome=route,
                         previous_id=previous, incoming_id=e["id"], id=link))
    return rows


def first_copy(attempts, packets, chunks, events, owner, size, origin, stop):
    """Первая копия в сети — все позиции хотя бы по одному разу, даже у разных получателей."""
    received = defaultdict(list)
    unique = 0
    full = confirmed = first_repeat = early = None
    for at, uid, begin, end in sorted(chunks):
        req = attempts.get(uid, {})
        if at > stop or "block" not in req:
            continue
        unique += add_range(received[req.get("file"), req["block"]], begin, end)
        if unique >= size:
            full = at
            break
    sent = defaultdict(list)
    repeat = before = 0
    for event, at, uid, begin, end, *_ in sorted(packets, key=lambda p: p[1]):
        req = attempts.get(uid, {})
        if event != "tx" or at > stop or req.get("holder") != owner or "block" not in req:
            continue
        overlap = end - begin - add_range(sent[req.get("file"), req["block"]], begin, end)
        if overlap:
            first_repeat = first_repeat or at
            repeat += overlap
            if full is None or at < full:
                before += overlap
    for event in sorted(events, key=lambda e: int(e["t"])):
        at = int(event["t"])
        if at > stop or event["node"] != owner:
            continue
        if event["event"] == "seeded":
            confirmed = confirmed or at
        if event.get("early") == "1":
            early = early or at

    def ms(t):
        return (t-origin)/1000 if t is not None else None
    return dict(unique_rx=unique, full_ms=ms(full), confirmed_ms=ms(confirmed), early_ms=ms(early),
                first_repeat_ms=ms(first_repeat), repeat_tx=repeat, repeat_before_full=before)


def distribution(attempts, chunks, nodes, owner, start, stop):
    """Фактические деревья каждой позиции. Учитываем первую запись RX, пропуски в истории не достраиваем."""
    paths, edges, loads = [], Counter(), []
    parents, fanout = {}, Counter()
    sent, received, repeats, switches, adjacent = (Counter() for _ in range(5))
    duplicate = unknown = 0
    for at, uid, begin, end in sorted(chunks):
        if at > stop:
            break
        a = attempts.get(uid, {})
        s, v = a.get("holder"), a.get("receiver")
        if s not in nodes or v not in nodes or "block" not in a:
            unknown += end - begin
            continue
        key = (a.get("file"), int(a["block"]), begin, end)
        if (key, v) in parents:
            duplicate += end - begin
            continue
        history = parents.get((key, s))
        prefix = owner if s == owner else history["path"] if history else ""
        n = end - begin
        sent[s] += n
        received[v] += n
        lane = begin // 4096 % 8
        edges[s, v, lane] += n
        if fanout[key, s]:
            repeats[s] += n
        fanout[key, s] += 1
        row = dict(file=key[0], block=key[1], part=begin//4096, lane=lane, begin=begin, bytes=n, receiver=v, holder=s,
                   time_s=(at-start)/1e6, path=prefix + ">" + v if prefix else "", depth=prefix.count(">")+1 if prefix else None,
                   hop_ms=(at-history["rx_us"])/1000 if history else None, rx_us=at)
        parents[key, v] = row
        paths.append(row)
    for (key, v), row in parents.items():
        row["children"] = fanout[key, v]
        prev = parents.get(((key[0], key[1], key[2]-32768, key[2]-32768+4096), v))
        if prev:
            adjacent[v] += 1
            switches[v] += prev["holder"] != row["holder"]
    for node in sorted(nodes):
        loads.append(dict(node=node, received=received[node], delivered=sent[node], repeat_bytes=repeats[node],
                          distinct_bytes=sent[node]-repeats[node], switches=switches[node], adjacent=adjacent[node],
                          peers=len({v for s, v, _ in edges if s == node})))
    depth = [r["depth"] for r in paths if r["depth"] is not None]
    total = sum(sent.values())
    stats = dict(delivered=total, author=sent[owner], author_repeat=repeats[owner], repeated=sum(repeats.values()),
                 repeated_rx=duplicate, unknown_rx=unknown, missing_path=len(paths)-len(depth),
                 jain=round(total**2/(len(nodes)*sum(k*k for k in sent.values())), 4) if total else None,
                 only_receivers=sum(not sent[v] and bool(received[v]) for v in nodes if v != owner),
                 mean_depth=round(sum(depth)/len(depth), 2) if depth else None, max_depth=max(depth, default=None),
                 max_children=max(fanout.values(), default=0), switches=sum(switches.values()), adjacent=sum(adjacent.values()))
    return stats, paths, loads, [dict(holder=s,receiver=v,lane=i,bytes=n) for (s,v,i),n in sorted(edges.items())]


def coordination(search, chunks, names, origin, stop):
    """Связать запрос помощи, ответ другой ветви, приоритетный REQ и полезные DATA одного UUID."""
    events = defaultdict(dict)
    for e in search:
        if e["event"].startswith("path_") and e.get("id") and int(e["t"]) <= stop:
            events[e["id"]][e["event"]] = e
    received = Counter()
    first = {}
    for at, uid, begin, end in chunks:
        if uid in events and at <= stop:
            received[uid] += end-begin
            first[uid] = min(first.get(uid, at), at)
    rows = []
    for uid, trace in events.items():
        alert = trace.get("path_alert")
        if not alert:
            continue
        start = int(alert["t"])
        query = trace.get("path_query", {})
        state = trace.get("path_state", {})
        guide = trace.get("path_guide", {})
        result = trace.get("path_result", {})
        tx = trace.get("path_priority", {})
        reason = trace.get("path_skip", {}).get("reason") or result.get("decision") or "no_reply"
        rows.append(dict(time_s=(start-origin)/1e6, id=uid, receiver=alert["node"], mask=alert["mask"],
                         coordinator=names.get(alert["peer"], alert["peer"]), candidate=names.get(query.get("peer"), query.get("peer")),
                         offset=alert["offset"], idle_ms=alert["idle_ms"], queried=int(bool(query)), answered=int(bool(state)),
                         parts=state.get("parts"), slots=state.get("slots"), lead_parts=guide.get("lead_parts"),
                         commanded=int(bool(guide)), priority=int(bool(tx)),
                         tx_over_limit=int(bool(tx) and int(tx["active"]) >= int(tx["slot_limit"])),
                         result="received" if received[uid] else "no_data" if tx else reason,
                         first_ms=(first[uid]-start)/1000 if uid in first else None, received_bytes=received[uid],
                         control_bytes=sum(int(e.get("control_bytes", 0)) for e in trace.values())))
    totals = {key: sum(row[key] for row in rows) for key in
              ("queried", "answered", "commanded", "priority", "tx_over_limit", "control_bytes", "received_bytes")}
    totals.update(alerts=len(rows), outcomes=dict(Counter(row["result"] for row in rows)))
    return sorted(rows, key=lambda row: row["time_s"]), totals


def piece_history(paths, trails, names):
    """Последняя полученная цепочка полосы может отличаться от пути конкретной части."""
    lookup = {}
    for key, name in names.items():
        if len(key) != 64:
            continue
        short = int.from_bytes(hashlib.sha256(bytes.fromhex(key)).digest()[:4], "big") & 0x7fffffff
        lookup[short] = name if short not in lookup else None
    rows = []
    for path in paths:
        f = trails.get((path["receiver"], path["rx_us"], path["begin"]))
        if not f:
            continue
        chain = []
        for raw in f["trail"].split(",") if f["trail"] != "-" else []:
            node, ms, held, free, flags, parts, load, interval, delay = raw.split(":")
            label = lookup.get(int(node, 16)) or node
            origin = bool(int(flags) & 2)
            chain.append(label)
            rows.append(dict(time_s=path["time_s"], receiver=path["receiver"], block=path["block"], part=path["part"],
                             lane=path["lane"], hop=len(chain), node=label, received_ms=None if origin else int(ms),
                             enqueued_ms=int(ms)+int(held) if int(held)<65535 else None, held_ms=int(held), slots=int(free), received_parts=int(parts),
                             used=int(load)&15, pressure=(int(load)>>4)&1, demand=(int(load)>>5)&1,
                             interval_ms=(int(interval)-1)*10 if int(interval) else None,
                             tx_delay_ms=(int(delay)-1)*10 if int(delay) else None,
                             synced=int(not int(flags)&1), origin=int(origin), local_rx_ms=int(f["recv_ms"]), local_synced=int(f["synced"])))
        sent = int(parts) if chain else 0
        path.update(progress_path=">".join(chain+[path["receiver"]]), progress_hops=len(chain),
                    sender_match=int(bool(chain) and chain[-1] == path["holder"] and sent > path["part"]//8),
                    sender_ahead=sent - path["part"]//8 - 1 if chain else None)
    return rows


def data_participants(nodes, owner, manager, recipients, names, search):
    """Множество для оценки файла. Сетевые счётчики собираем по всем, включая координатора."""
    if not manager:
        return nodes
    participants = {k: v for k, v in nodes.items() if k != manager}
    if manager not in nodes or manager == owner or set(recipients) != participants.keys() - {owner}:
        raise ValueError(f"Несогласованный состав раздачи с координатором {manager}")
    for row in search:
        event = row["event"]
        peer = names.get(row.get("peer"), row.get("peer"))
        if event == "plan_leader" and row["node"] == owner and peer != manager:
            raise ValueError(f"Автор выбрал {peer} вместо выделенного координатора {manager}")
        if event == "plan_edge" and (peer == manager or names.get(row.get("receiver"), row.get("receiver")) == manager):
            raise ValueError(f"Координатор {manager} попал в план передачи полос")
        if row["node"] == manager and event in ("begin", "plan_status", "request", "assigned"):
            raise ValueError(f"Координатор {manager} начал участвовать в загрузке, событие {event}")
    return participants


def report(directory):
    verified, restarts, settings = {}, {}, {}
    manager, recipients = None, []
    changes = defaultdict(list)
    interruption_requested = False
    size = stop = start = 0
    nodes, before, names, uploads = {}, {}, {}, []
    shaping = {}
    ingress_rates = defaultdict(list)
    clean = profile_uplink = profile_inflight = False
    transport_ids, local_ips = {}, {}
    with (directory / "events.jsonl").open() as log:
        for line in log:
            event = json.loads(line)
            if event.get("command", "").strip().partition(" ")[0] in ("freeze", "kill", "offline", "restart"):
                interruption_requested = True
            if "identities" in event:
                clean = event.get("clean", False)
                profile_uplink = event.get("profile_uplink", False)
                profile_inflight = event.get("profile_inflight", False)
                transport_ids = event.get("transport_ids", {})
                local_ips = event.get("local_ips", {})
                clean_kbps = event.get("clean_kbps", 1000)
                clean_up_kbps = event.get("clean_up_kbps", clean_kbps)
                author_up_kbps = event.get("author_up_kbps") or clean_up_kbps
                settings = {k: event[k] for k in ("search_width", "suggestions", "rx_peers", "unique_lan_ports", "coordinator") if k in event}
                names = event["identities"]
                owner = next(iter(names.values()))
                nodes = {n: dict(node=n, requests=0, backup=0, waiting_source=0, sent_bytes=0, queue_us=0, source_us=0)
                         for n in names.values()}
            if event.get("stage") == "distribution_roles":
                manager, recipients = event["manager"], event["receivers"]
                for name, row in nodes.items():
                    row["role"] = "coordinator" if name == manager else "author" if name == owner else "receiver"
            if event.get("stage") == "published":
                size = event["kib"] * 1024
            if event.get("stage") in ("all_verified", "download_timeout"):
                stop = event["t"]
            if event.get("stage") == "process_restart":
                restarts[event["node"]] = event["t"]
            if "node" not in event:
                continue
            n = event["node"]
            if n == manager and ("download_requested_s" in event or "verified_s" in event):
                raise ValueError(f"Для координатора {manager} запущено скачивание")
            if "scenario_state" in event:
                changes[n].append((event["t"], event["scenario_state"]))
            if "download_requested_s" in event and not start:
                start = event["t"] - round(event["download_requested_s"] * 1e6)
            if "upload" in event:
                uploads.append(event)
            if event.get("ingress") in ("throttled", "restored", "speed", "restore"):
                ingress_rates[n].append((event["t"], event["rate_Bps"]))
            if clean and ("upload" in event or "ingress" in event):
                key, direction = ("upload", "up") if "upload" in event else ("ingress", "down")
                if event[key] == "before":
                    shaping[n, direction] = event
                elif event[key] == "after" and (n, direction) in shaping:
                    first = shaping[n, direction]
                    if first["rate_Bps"] != event["rate_Bps"] or first["drops"] > event["drops"]:
                        raise ValueError(f"{n} {direction} shaper changed during download")
                    nodes[n][direction + "_drops"] = event["drops"] - first["drops"]
                    nodes[n][direction + "_Bps"] = event["rate_Bps"]
                    nodes[n][direction + "_initial_backlog"] = first["backlog"]
                    nodes[n][direction + "_final_backlog"] = event["backlog"]
            if event.get("counters") == "before":
                before[n] = event
                for field in ("down_kbps", "up_kbps", "rtt_ms", "loss_pct"):
                    nodes[n][field] = event[field]
                if not clean:
                    nodes[n]["down_Bps"] = event["down_kbps"] * 125
            if event.get("counters") == "after" and n in before:
                for direction in ("rx", "tx"):
                    nodes[n]["eth0_" + direction] = event[direction] - before[n][direction]
                nodes[n]["interval_s"] = (event["t"] - before[n]["t"]) / 1e6
            if "verified_s" in event:
                verified[n] = event["t"]
                nodes[n]["verified_s"] = event["verified_s"]
            if event.get("rpc") == "attachment_status":
                nodes[n]["slow_status_ms"] = max(event["ms"], nodes[n].get("slow_status_ms", 0))
    routes = []
    uplink = Uplink(uploads, transport_ids, local_ips) if profile_uplink else None
    trails, slots = {}, []
    attempts, chunks, probes, samples, search, packets, connections = read_attempts(directory, names, nodes, routes, uplink, trails, slots)
    participants = data_participants(nodes, owner, manager, recipients, names, search)
    requests = sorted((r for r in attempts.values() if "request_us" in r), key=lambda r: r["request_us"])
    groups = defaultdict(list)
    for row in attempts.values():
        if "release_us" in row and "provider" in row:
            sender = nodes[row["provider"]]
            sender["sent_bytes"] += int(row["sent"])
            for key in ("queue_us", "source_us"):
                sender[key] += int(row[key])
            if "credit_wait_us" in row:
                if int(row["credit_wait_us"]) + int(row["router_wait_us"]) != int(row["queue_us"]):
                    raise ValueError(f"Время ожидания отправки не совпадает с суммой составляющих, id={row['id']}")
                for key in ("credit_wait_us", "router_wait_us"):
                    sender[key] = sender.get(key, 0) + int(row[key])
    # Считаем только точное совпадение фактических границ после уже принятого DONE.
    # Параллельная страховка, начатая до первого успеха, сюда не попадает.
    completed = {}
    for row in requests:
        if row["result"] == "ok" and "actual_start" in row:
            key = (row["receiver"], row["file"], row["block"], row["actual_start"], row["actual_end"], mask_at(row, row["result_us"]), row.get("cursors"))
            completed[key] = min(row["result_us"], completed.get(key, row["result_us"]))
    for row in requests:
        receiver = nodes[row["receiver"]]
        receiver["requests"] += 1
        receiver["backup"] += row["kind"] == "backup"
        key = (row["receiver"], row["file"], row["block"], row.get("actual_start"), row.get("actual_end"), int(row.get("mask",0)), row.get("cursors"))
        repeated = key in completed and completed[key] < row["request_us"]
        row["resent_after_ok"] = int(row.get("sent", 0)) if repeated else 0
        receiver["resent_after_ok"] = receiver.get("resent_after_ok", 0) + row["resent_after_ok"]
        if row.get("covered") == "1":
            receiver["covered_requests"] = receiver.get("covered_requests", 0) + 1
        outcome = "result_" + row["result"]
        receiver[outcome] = receiver.get(outcome, 0) + 1
        key = tuple(row[k] for k in ("receiver", "holder", "file", "block", "start", "end"))
        if row["kind"] != "check":
            groups[key + (row.get("mask"),row.get("cursors"))].append(row)
    repeats = []
    for key, series in groups.items():
        if len(series) < 2:
            continue
        times = [r["request_us"] for r in series]
        repeats.append(dict(receiver=key[0], holder=key[1], file=key[2], block=key[3], start=key[4], end=key[5], mask=key[6], cursors=key[7],
                            resent_after_ok=sum(r["resent_after_ok"] for r in series),
                            count=len(series), span_ms=(times[-1] - times[0]) / 1000,
                            min_interval_ms=min(b-a for a, b in zip(times, times[1:])) / 1000,
                            kinds=dict(Counter(r["kind"] for r in series)), results=dict(Counter(r["result"] for r in series))))
    repeats.sort(key=lambda r: -r["count"])
    summary = dict(requests=len(requests), verified=sum("verified_s" in n for n in nodes.values()),
                   resent_after_ok=sum(r["resent_after_ok"] for r in requests),
                   without_request=len(attempts)-len(requests), without_received=sum("received_us" not in r for r in requests),
                   results=dict(Counter(r["result"] for r in requests)), repeats=repeats)
    if not requests:
        raise ValueError("Нет MD_EVENT request. Проверьте --profile-media, сборку ядра и этап запуска загрузок.")
    for row in connections:
        row["time_s"] = (row["open_us"] - requests[0]["request_us"]) / 1e6
        for field in ("up", "close", "first_request"):
            if field + "_us" in row:
                row[field + "_ms"] = (row[field + "_us"] - row["open_us"]) / 1000
    write_csv(directory / "cm_candidates.csv", connections)
    summary["cm_candidates"] = dict(opened=len(connections), ready=sum("up_us" in r for r in connections),
                                    used=sum(bool(r["requests"]) for r in connections),
                                    replaced_pending=sum(r.get("reason") == "replaced" and "up_us" not in r for r in connections))
    reservations = [r for r in requests if r.get("reserve") == "1" or "granted_us" in r]
    if reservations:
        times = sorted(r["reservation_ms"] for r in reservations if "reservation_ms" in r)
        summary["reservations"] = dict(requested=len(reservations), granted=len(times),
                                       confirmed=sum("confirm_us" in r for r in reservations),
                                       retries=sum(e["event"] == "reserve_retry" for e in search),
                                       expired=sum(e["event"] == "reserve_end" and e["reason"] == "timeout" for e in search),
                                       median_ms=median(times) if times else None,
                                       p95_ms=times[(95*len(times)-1)//100] if times else None)
    sent = [r for r in attempts.values() if "enqueued_us" in r]
    if any("rx_cm_us" in r or "tx_up_us" in r for r in requests):
        waits = sorted(r["tx_connect_ms"] for r in requests if "tx_connect_ms" in r)
        receive = list({(r["receiver"], r["holder"], r["rx_open_us"]): r["rx_connect_ms"]
                        for r in requests if "rx_connect_ms" in r}.values())
        # Два независимых события UP. При резерве request означает RESERVE, готовность
        # получателя обещает только confirm. При добавлении полос сразу идёт BLOCK_REQ.
        def barrier(row):
            endpoint = "confirm_us" if row.get("reserve") == "1" or "confirm_us" in row else "request_us"
            order = ["rx_up_us", "rx_cm_us", endpoint, "received_us", "enqueued_us"]
            if endpoint == "confirm_us":
                if not all(key in row for key in ("request_us", "reserved_us", "granted_us", "tx_cm_open_us")):
                    return None
            if "tx_up_us" not in row or not all(key in row for key in order):
                return None
            if endpoint == "confirm_us":
                if not row["request_us"] <= row["reserved_us"] <= row["granted_us"] <= row["rx_cm_us"]:
                    return False
                if not row["reserved_us"] <= row["tx_cm_open_us"] <= row["tx_up_us"]:
                    return False
            return (row["tx_up_us"] <= row["enqueued_us"] and
                    all(row[a] <= row[b] for a, b in zip(order, order[1:])))

        evidence = [barrier(r) for r in sent]
        summary["connections"] = dict(
            rx_connect_median_ms=median(receive) if receive else None,
            rx_connect_p95_ms=sorted(receive)[(95*len(receive)-1)//100] if receive else None,
            sent=len(sent),
            missing_evidence=evidence.count(None),
            wrong_order=evidence.count(False),
            paths=dict(Counter(r.get("tx_path", "unknown") for r in sent)),
            tx_connect_median_ms=median(waits) if waits else None,
            tx_connect_p95_ms=waits[(95*len(waits)-1)//100] if waits else None)
    if uplink:
        summary["uplink"] = uplink.write(directory, nodes)
    if uploads:
        write_uploads(directory, uploads, requests[0]["request_us"])
    summary["planner"] = write_search(directory, names, attempts, search, requests[0]["request_us"])
    if manager:
        summary["planner"]["coordinator"] = manager
        summary["planner"]["recipients"] = len(recipients)
        print("MEDIA coordinator", manager, "receivers", len(recipients), "no file requests or DATA")
    if routes:
        summary["routes"] = write_routes(directory, requests, routes, nodes, stop)
    summary["transfers"] = transfer_diagnostics(directory, attempts, search, chunks, packets, requests[0]["request_us"], stop)
    if size and stop:
        stats, paths, loads, edges = distribution(attempts, chunks, participants, owner, requests[0]["request_us"], stop)
        summary["distribution"] = stats
        summary["first_copy"] = first_copy(attempts, packets, chunks, search, owner, size, requests[0]["request_us"], stop)
        print("MEDIA first copy", summary["first_copy"])
        commands, summary["coordination"] = coordination(search, chunks, names, requests[0]["request_us"], stop)
        if commands:
            write_csv(directory / "coordination.csv", commands)
        if trails:
            history = piece_history(paths, trails, names)
            write_csv(directory / "history.csv", history)
            tx = [p for p in packets if p[0] == "tx" and p[1] <= stop and p[-1].get("path_bytes")]
            summary["piece_history"] = dict(parts=len(paths), hops=len(history), sender_matches=sum(p.get("sender_match", 0) for p in paths),
                                            ahead=sum(bool(p.get("sender_ahead")) for p in paths),
                                            max_hops=max((p.get("progress_hops", 0) for p in paths), default=0),
                                            tx_bytes=sum(p[4]-p[3] for p in tx), header_bytes=sum(int(p[-1]["path_bytes"]) for p in tx))
        write_csv(directory / "paths.csv", paths)
        write_csv(directory / "loads.csv", loads)
        write_csv(directory / "edges.csv", edges)
        print("MEDIA distribution", stats)
        summary["incomplete_rx"] = snapshots(directory, participants, requests, chunks, owner, size, verified, restarts, stop)
        if summary["incomplete_rx"]:
            print("WARNING: неполный журнал RX у проверенных узлов", summary["incomplete_rx"])
    for probe in probes:
        attempt = attempts.get(probe["id"], {})
        if probe["decision"] != "drop" or "receiver" not in attempt:
            continue
        # Восстановление — первый новый байт отключённого диапазона от другого держателя.
        begin_offset = int(attempt.get("actual_start", attempt["start"]))
        end = int(attempt.get("actual_end", attempt["end"]))
        for t, uid, begin, limit in sorted(chunks):
            if t <= int(probe["t"]) or limit <= begin_offset or begin >= end:
                continue
            if attempt.get("cursors") and not mask_at(attempt, int(probe["t"])) & (1 << (begin // 4096 % 8)):
                continue
            other = attempts[uid]
            if other["holder"] != attempt["holder"] and all(other[k] == attempt[k] for k in ("receiver", "file", "block")):
                probe["replacement"] = other["holder"]
                probe["recovery_ms"] = (t - int(probe["t"])) / 1000
                break
    for filename, rows, columns in (("probes", probes, "node,t,id,peer,slots,decision"),
                                    ("tx_samples", samples, "node,t,slots,limit,delay_us"),
                                    ("tx_slots", slots, "node,t,id,peer,block,ready,queued,queue_us,inflight,ack")):
        path = directory / (filename + ".csv")
        if rows:
            rows.sort(key=lambda r: int(r["t"]))
            for row in rows:
                row["time_s"] = (int(row["t"]) - requests[0]["request_us"]) / 1e6
            write_csv(path, rows)
        else:
            path.write_text(columns + "\n")
    # Отсутствие received в журнале само по себе не доказывает потерю пакета.
    for row in requests:
        if row["result"] != "stall":
            continue
        if "received_us" not in row:
            reason = "no_receive_log"
        elif row["received_us"] > row["result_us"]:
            reason = "late_request"
        elif "reply_us" not in row:
            reason = "no_reply_log"
        elif row["reply_us"] > row["result_us"]:
            reason = "late_reply"
        else:
            reason = "reply_logged_before_timeout"
        row["stall_stage"] = reason
    if interruption_requested and not changes:
        print("WARNING: нет границ сценарного отключения, отдельный зачёт недоступен")
    elif start and stop:
        summary["score"] = delivery_score(participants, owner, changes, start, stop)
        print("MEDIA score", summary["score"])
        if changes:
            lanes = disruption_lanes(changes, requests, sorted(chunks), restarts)
            write_csv(directory / "disruptions.csv", lanes)
            print("MEDIA disrupted lanes", len(lanes), "received from another supplier", sum(bool(r["replacement"]) for r in lanes))
    if clean:
        for node in nodes.values():
            upload = author_up_kbps if node["node"] == owner else clean_up_kbps
            for direction, kbps in (("up", upload), ("down", clean_kbps)):
                if node.get(direction + "_Bps") != kbps * 125:
                    raise ValueError(f"{node['node']} {direction} missing or invalid {kbps} kbit/s shaper")
        drops = sum(node[d + "_drops"] for node in nodes.values() for d in ("up", "down"))
        summary["clean"] = dict(nodes=len(nodes), kbps=clean_kbps, up_kbps=clean_up_kbps,
                                author_up_kbps=author_up_kbps, added_rtt_ms=0, shaper_drops=drops)
        if stop and requests:
            coverage, lane_coverage = source_coverage(attempts, packets, chunks, owner, requests[0]["request_us"], stop)
            if coverage:
                write_csv(directory / "coverage.csv", coverage)
                write_csv(directory / "lane_coverage.csv", lane_coverage)
                summary["clean"].update({k: v for k, v in coverage[-1].items() if k != "time_s"})
        if start and stop:
            summary["clean"].update(startup_times(attempts, packets, chunks, samples, owner, start, stop))
        print("MEDIA clean", summary["clean"])
        if drops:
            print("WARNING: потери в ограничителях скорости, см. nodes.csv")
    if size and stop and requests and all(n.get("down_Bps") for n in nodes.values() if n["node"] != owner):
        excluded = set(summary.get("score", {}).get("excluded", []))
        if clean:
            excluded.update(ingress_rates)
        counters = ingress_samples(directory / "ingress.csv")
        with (directory / "snapshots.csv").open() as source:
            usage, summary["capacity"] = receiver_capacity(csv.DictReader(source), participants, ingress_rates,
                                                          requests[0]["request_us"], excluded, counters)
        write_csv(directory / "capacity.csv", usage)
        print("MEDIA receiver capacity", summary["capacity"])
        if clean and ingress_rates:
            slow = {n: [(changes[0][0], "throttled")] for n, changes in ingress_rates.items()}
            impacted = disruption_lanes(slow, [r for r in requests if r["request_us"] <= stop],
                                        sorted(c for c in chunks if c[0] <= stop), restarts)
            branch_progress(impacted, paths)
            write_csv(directory / "branch_lanes.csv", impacted)
            summary["capacity"]["affected_lanes"] = len(impacted)
    search_metrics(summary, requests, nodes, settings, search)
    if stop and "seed_moves" in summary:
        continuations = seed_continuations(attempts, chunks, search, requests[0]["request_us"], stop)
        if continuations:
            write_csv(directory / "seed_moves.csv", continuations)
            summary["seed_moves"]["continuations"] = dict(Counter(r["outcome"] for r in continuations))
    summary["allocation"] = allocation_metrics(requests, search)
    summary["stripe_moves"] = sum(len(r.get("moves", ())) for r in requests)
    summary["probes"] = dict(Counter(r["decision"] for r in probes))
    write_csv(directory / "attempts.csv", requests)
    write_csv(directory / "nodes.csv", list(nodes.values()))
    if size and stop:
        # Включаем последнюю границу среза, даже если на ней узел ещё выключен.
        origin = requests[0]["request_us"]
        pauses = {node: [[(a-origin)/1e6, (b-origin)/1e6] for a, b in scenario_pauses(events, origin, stop+1)]
                  for node, events in changes.items()}
        write_progress(directory, summary, pauses)
    (directory / "media-report.json").write_text(json.dumps(summary, indent=2) + "\n")
    if profile_inflight:
        import media_inflight
        media_inflight.report(directory, requests[0]["request_us"], stop, transport_ids)
    return summary


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--progress-only", action="store_true", help="Обновить прогресс по сохранённым CSV и media-report.json")
    args = parser.parse_args()
    try:
        if args.progress_only:
            path = args.directory / "media-report.json"
            summary = json.loads(path.read_text())
            write_progress(args.directory, summary)
            path.write_text(json.dumps(summary, indent=2) + "\n")
        else:
            summary = report(args.directory)
    except (OSError, ValueError, KeyError) as exc:
        parser.error(f"Ошибка разбора медиапередач — {exc}")

    print(f"MEDIA requests={summary['requests']} results={summary['results']} repeated_ranges={len(summary['repeats'])}")
    if summary["resent_after_ok"]:
        print(f"WARNING: MEDIA repeated after OK, bytes={summary['resent_after_ok']}")
    if summary["repeats"]:
        print("MEDIA most repeated", summary["repeats"][0])
