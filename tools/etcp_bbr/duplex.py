#!/usr/bin/env python3
"""Сравнить две серии test_etcp_multipath bidirectional по полным замерам каждого направления."""

import argparse
import csv
import json
from collections import Counter, defaultdict
from pathlib import Path


FIELDS = ("wire_sent_bytes", "ack_only_packets", "ack_only_wire_bytes", "ack_piggy_packets", "ack_piggy_bytes",
          "ack_entries", "ack_delay_sum_us", "retries", "dt_us", "ack_other_bytes", "ack_repeat_bytes", "ack_repeat_piggy_bytes")
PATHS = ((1, 0), (2, 1), (3, 0), (3, 1))


def measure(path):
    with path.with_suffix(".csv.checks.csv").open() as stream:
        checks = list(csv.DictReader(stream))
    if not checks or any(row["case"] != "bidirectional" for row in checks):
        raise ValueError(f"{path} — ожидались проверки bidirectional")
    # Полезная скорость общая для обоих путей. У каждого пути свои ACK и полный объём Ethernet.
    app = {(int(r["mask"]), int(r["side"])): int(r["actual"]) for r in checks if r["check"].startswith("application goodput")}
    complete = {(int(r["mask"]), int(r["side"])) for r in checks if r["check"].startswith("complete ordered delivery")}
    totals = defaultdict(Counter)
    with path.open() as stream:
        reader = csv.DictReader(stream)
        if not set(FIELDS).issubset(reader.fieldnames or ()):
            raise ValueError(f"{path} — для полного учёта ACK_REPEAT нужен новый замер")
        for r in reader:
            if r["phase"] != "steady":
                continue
            t = totals[int(r["mask"]), int(r["path"]), int(r["side"])]
            for field in FIELDS:
                t[field] += int(r[field])
    for mask, link in PATHS:
        for side in (0, 1):
            t = totals[mask, link, side]
            if ((mask, side) not in app or (mask, side) not in complete or not t["wire_sent_bytes"]
                    or not t["dt_us"] or not t["ack_entries"]):
                raise ValueError(f"{path} — неполный замер mask={mask}, path={link}, side={side}")
            cost = t["ack_only_wire_bytes"] + t["ack_piggy_bytes"] + t["ack_other_bytes"]
            if t["ack_repeat_bytes"] > cost or t["ack_repeat_piggy_bytes"] > min(t["ack_piggy_bytes"], t["ack_repeat_bytes"]):
                raise ValueError(f"{path} — некорректный объём ACK_REPEAT mask={mask}, path={link}, side={side}")
            failed = any(r["passed"] == "0" and int(r["mask"]) == mask and int(r["side"]) in (-1, side)
                         and int(r["path"]) in (-1, link) for r in checks)
            yield dict(mask=mask, path=link, side=side, failed=int(failed), app=app[mask, side],
                       cost=100*cost/t["wire_sent_bytes"], ack_kbps=8000*cost/t["dt_us"],
                       repeat_kbps=8000*t["ack_repeat_bytes"]/t["dt_us"], repeat_piggy_kbps=8000*t["ack_repeat_piggy_bytes"]/t["dt_us"],
                       separate=t["ack_only_packets"]*1e6/t["dt_us"], piggy=t["ack_piggy_packets"]*1e6/t["dt_us"],
                       size=t["ack_piggy_bytes"]/t["ack_piggy_packets"] if t["ack_piggy_packets"] else None,
                       hold=t["ack_delay_sum_us"]/t["ack_entries"],
                       retries=t["retries"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("before", "after", "output"):
        parser.add_argument(name, type=Path)
    args = parser.parse_args()
    files = [sorted(folder.glob("*.csv.checks.csv")) for folder in (args.before, args.after)]
    if not files[0] or [f.name for f in files[0]] != [f.name for f in files[1]]:
        parser.error("В обоих каталогах должны быть одноимённые пары *.csv и *.csv.checks.csv")
    data = []
    for version, series in enumerate(files):
        for checks in series:
            path = checks.with_name(checks.name[:-len(".checks.csv")])
            data.extend(dict(version=version, run=path.stem, **row) for row in measure(path))
    args.output.mkdir(parents=True, exist_ok=False)
    with (args.output/"duplex.csv").open("w", newline="") as out:
        writer = csv.DictWriter(out, list(data[0]))
        writer.writeheader()
        writer.writerows(data)
    html = Path(__file__).with_suffix(".html").read_text(encoding="utf-8")
    report = args.output/"duplex.html"
    report.write_text(html.replace("__DATA__", json.dumps(data).replace("<", r"\u003c")), encoding="utf-8")
    print(f"{report} — {len(files[0])} пар, {len(data)} замеров по путям и направлениям")


if __name__ == "__main__":
    main()
