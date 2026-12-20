"""Задержка пакета у каждого посредника. Все интервалы измеряются по часам одного процесса."""

import csv
import json
from collections import Counter, defaultdict
from pathlib import Path


def transit_rows(lines, names):
    """Считаем возможности отправки по фактическим TX в тот же выход, включая локальные службы."""
    outputs = defaultdict(list)
    empty = defaultdict(list)
    pending = defaultdict(dict)
    busy = Counter()
    for line in lines:
        if " op=quit" in line:
            break
        if "router transit queue action=" in line:
            fields = line.split("router transit queue ", 1)[1]
        elif "router wire TX " in line and " t_us=" in line:
            fields = line.split("router wire TX ", 1)[1]
        else:
            continue
        row = dict(item.split("=", 1) for item in fields.split() if "=" in item)
        hop = row["out"]
        waiting = pending[hop]
        if not waiting and row.get("action") != "enqueue":
            continue
        out = outputs[hop]
        free = empty[hop]
        t = int(row["t_us"])
        pos = len(free)
        if row.get("input") == "0":
            free.append(t)
        pair = row["group"], row["src"], row["dst"]
        if "action" not in row:
            out.append((t, pair, row["svc"], int(row["hops"]), int(row["bytes"])))
            continue
        key = row["entry"]
        if row["action"] == "enqueue":
            waiting[key] = row, len(out), busy[hop, pair], pos
            continue
        if row["action"] == "busy":
            busy[hop, pair] += 1
            continue
        if key not in waiting:
            continue
        start, index, blocked, pos = waiting.pop(key)
        sent = out[index:]
        begin = int(start["t_us"])
        first = sent[0][0] if sent else t if row["action"] in ("chosen", "send") else None
        yield dict(out=names.get(row["out"], row["out"]), src=names.get(row["src"], row["src"]),
                   dst=names.get(row["dst"], row["dst"]), group=row["group"], svc=row["svc"], epoch=row["epoch"],
                   seq=row["seq"], flags=row["flags"], action=row["action"], enqueue_us=begin, leave_us=t,
                   wait_ms=(t - begin) / 1000, first_tx_ms=(first - begin) / 1000 if first is not None else None,
                   first_empty_ms=(free[pos] - begin) / 1000 if pos < len(free) else None,
                   depth=start["depth"], payload=start["payload"], queue_bytes=start["bytes"], pairs=start["pairs"],
                   input=start["input"], input_bytes=start["input_bytes"], busy_checks=busy[hop, pair] - blocked,
                   other_tx=len(sent), local_tx=sum(hops == 1 for _, _, _, hops, _ in sent),
                   same_pair_tx=sum(target == pair for _, target, _, _, _ in sent),
                   wire_bytes=sum(size for _, _, _, _, size in sent),
                   services=" ".join(f"{svc}={n}" for svc, n in Counter(item[2] for item in sent).most_common()))
        if not waiting:
            out.clear()
            free.clear()


def report_transit(directory):
    """Сохранить интервалы завершённых ожиданий. Возвращает самый долгий случай и число записей."""
    nodes = json.loads((directory / "nodes.json").read_text())
    names = {node["id"]: name for name, node in nodes.items()}
    longest = None
    count = 0
    with (directory / "transit.csv").open("w", newline="") as output:
        for node in nodes:
            with (directory / node / "utun.log").open(errors="replace") as log:
                for interval in transit_rows(log, names):
                    row = dict(node=node, **interval)
                    if not count:
                        writer = csv.DictWriter(output, row.keys())
                        writer.writeheader()
                    writer.writerow(row)
                    count += 1
                    if not longest or row["wait_ms"] > longest["wait_ms"]:
                        longest = row
    return dict(packets=count, longest=longest)


if __name__ == "__main__":
    import sys
    print(json.dumps(report_transit(Path(sys.argv[1])), indent=2))
