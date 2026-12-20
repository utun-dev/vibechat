"""Срезы очередей, проверка окон при допуске и переходы по (epoch,seq) на общем CLOCK_BOOTTIME."""
import base64
import csv
import gzip
import json
from collections import Counter, defaultdict
from contextlib import ExitStack
from pathlib import Path


def records(folder, names, origin, stop):
    """Часы узлов общие, отсчёт в мкс от первого запроса файла, как в timeline.html."""
    for node in sorted(names.values()):
        directory = folder / node
        for path in [*sorted(directory.glob("utun-before-restart-*.log")), directory / "utun.log"]:
            with path.open(errors="replace") as log:
                for line in log:
                    if "MD_FLIGHT t=" not in line:
                        continue
                    fields = dict(x.split("=", 1) for x in line.split("MD_FLIGHT ", 1)[1].split())
                    stamp = int(fields["t"])
                    if not origin <= stamp <= stop:
                        continue
                    kind = fields.pop("kind")
                    row = dict(t=stamp - origin, node=node)
                    for key, value in fields.items():
                        if key in ("peer", "dst", "src"):
                            row[key] = names.get(value, value)
                        elif key in ("conn", "epoch", "remote", "waiter", "dir", "layer", "action"):
                            row[key] = value
                        elif key != "t":
                            row[key] = int(value)
                    yield kind, row


def add_links(conn, links):
    """Сумма окон UP — верхняя граница. Шейпер и занятые сокеты могут ограничить выход сильнее."""
    live = [l for l in links if l["up"] and l["init"] and not l["retiring"]]
    conn.update(up=len(live), up_limit=sum(l["limit"] for l in live), flight=sum(l["used"] for l in links),
                down_limit=sum(l["limit"] for l in links if not l["up"]))
    if conn["send"] + conn["ack"] != conn["used"]:
        raise ValueError(f"unacked mismatch {conn}")


def slices(events):
    # snapshot_conn пишет строки link сразу за conn. Контроль разных соединений и поколений обязателен.
    conn, links = None, []
    for kind, row in events:
        if kind == "link":
            if conn is None or any(conn[k] != row[k] for k in ("node", "conn", "gen", "t")):
                raise ValueError(f"orphan link {row}")
            links.append(row)
        elif conn:
            add_links(conn, links)
            yield "conn", conn
            conn, links = None, []
        if kind == "conn":
            conn = row
        else:
            yield kind, row
    if conn:
        add_links(conn, links)
        yield "conn", conn


def packet_rows(admits, hops, stop):
    """Один seq может уйти повторно другим маршрутом. Не склеиваем копии при неоднозначности."""
    for key, admit in admits.items():
        events = sorted(hops.get(key, ()), key=lambda r: r["t"])
        arrivals = [r for r in events if r["dir"] == "rx" and r["node"] == admit["dst"]]
        starts = sum(r["dir"] == "tx" and r["depth"] == 1 for r in events)
        seen = arrivals[0]["t"] if arrivals else None
        yield dict(src=admit["node"], dst=admit["dst"], epoch=key[0], seq=key[1], bytes=admit["bytes"],
                   enqueue_us=admit["t"] - admit["wait_us"], admit_us=admit["t"], wait_us=admit["wait_us"],
                   first_rx_us=seen, duration_us=(seen if seen is not None else stop) - admit["t"] + admit["wait_us"],
                   attempts=starts, depth=max((r["depth"] for r in events), default=0),
                   events=" ".join(f"{r['t']}:{r['node']}>{r['peer']}" if r["dir"] == "tx"
                                   else f"{r['t']}:{r['node']}<{r['peer']}" for r in events))


def report(folder, origin, stop, names):
    if not names or stop <= origin:
        raise ValueError("inflight requires transport IDs and a download interval")
    out = folder / "inflight"
    out.mkdir(exist_ok=True)
    stats, nodes = Counter(over=0), set(names.values())
    last = {}
    view, headers, admits, hops = defaultdict(list), {}, {}, defaultdict(list)
    with ExitStack() as stack:
        writers = {}

        def save(kind, row):
            if kind not in writers:
                path = out / (kind + ".csv.gz")
                f = stack.enter_context(gzip.open(path, "wt", compresslevel=1, newline=""))
                headers[kind] = list(row)
                writers[kind] = csv.writer(f)
                writers[kind].writerow(headers[kind])
            values = list(row.values())
            writers[kind].writerow(values)
            stats[kind] += 1
            if kind != "tick" and (kind != "route" or row["svc"] == 7):
                view[kind].append(values)

        for kind, row in slices(records(folder, names, origin, stop)):
            if kind == "tick":
                previous = last.get(row["node"], row)
                for key in ("admitted", "reserved", "routed"):
                    stats[key] += max(0, row[key] - previous[key])
                last[row["node"]] = row
            elif kind == "admit":
                stats["pair_over"] += row["pair"] > row["limit"]
                stats["pair_max_excess"] = max(stats["pair_max_excess"], row["pair"] - row["limit"])
                stats["pair_over_multiple"] += row["pair"] > row["limit"] and row["packets"] > 1
                stats["packets_over"] += row["packets"] > row["packet_limit"]
                if row["svc"] == 7:
                    admits[row["epoch"], row["seq"]] = row
            elif kind == "hop":
                hops[row["epoch"], row["seq"]].append(row)
            elif kind == "conn":
                stats["conn_over"] += row["used"] > row["limit"]
                stats["conn_max_excess"] = max(stats["conn_max_excess"], row["used"] - row["limit"])
                stats["conn_held"] += bool(row["next"] and row["used"] + row["next"] > row["limit"])
                stats["above_up"] += row["used"] > row["up_limit"]
                stats["down_credit"] += row["down_limit"] > 0 and row["used"] > 0
            elif kind == "link":
                stats["link_over"] += row["used"] > row["limit"]
                stats["link_max_excess"] = max(stats["link_max_excess"], row["used"] - row["limit"])
            save(kind, row)
        path = folder / "inflight-qdisc.csv"
        if path.exists():
            with path.open() as f:
                for row in csv.DictReader(f):
                    save("qdisc", dict(t=int(row["t"]) - origin, node=row["node"], side=row["side"],
                                       packets=int(row["packets"]), backlog=int(row["backlog"]), drops=int(row["drops"])))
    if nodes - last.keys() or not admits or not hops:
        raise ValueError(f"incomplete inflight trace, missing ticks for {nodes - last.keys()}, admits={len(admits)}, hops={len(hops)}")
    for key in ("admitted", "reserved", "routed"):
        if stats[key] <= 0:
            raise ValueError(f"missing inflight hook {key}")
    stats["duration_us"] = stop - origin
    rows = sorted(packet_rows(admits, hops, stop - origin), key=lambda r: -r["duration_us"])
    with (out / "packets.csv").open("w", newline="") as f:
        writer = csv.DictWriter(f, rows[0].keys())
        writer.writeheader()
        writer.writerows(rows)
    stats["media_multihop"] = sum(row["depth"] > 1 for row in rows)
    stats["bulk_multihop"] = sum(row["depth"] > 1 and row["bytes"] >= 4096 for row in rows)
    (out / "stats.json").write_text(json.dumps(stats, indent=2) + "\n")
    print("MEDIA inflight", dict(stats), flush=True)
    template = Path(__file__).with_suffix(".html").read_text()
    raw = json.dumps([headers, view, stats], separators=(",", ":")).encode()
    packed = base64.b64encode(gzip.compress(raw, compresslevel=2)).decode()
    (folder / "inflight.html").write_text(template.replace("__TRACE__", packed))
    if stats["over"] or stats["packets_over"]:
        raise ValueError(f"admission above a hard limit, see {out}")
    return stats


if __name__ == "__main__":
    import sys
    root = Path(sys.argv[1])
    with (root / "events.jsonl").open() as f:
        metadata = json.loads(next(f))
        end = next(row["t"] for row in map(json.loads, f) if row.get("stage") in ("download_timeout", "all_verified"))
    with (root / "attempts.csv").open() as f:
        start = min(int(row["request_us"]) for row in csv.DictReader(f) if row["request_us"])
    report(root, start, end, metadata["transport_ids"])
