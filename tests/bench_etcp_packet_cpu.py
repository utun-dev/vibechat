#!/usr/bin/env python3
"""Последовательное сравнение benchmark-бинарников; CPU affinity, сырые логи и JSON/CSV.

До запуска положить bench-normal и bench-nolog в --output. Компиляцию выполняет build.sh.
Сборки чередуются внутри каждого повтора, чтобы нагрев/частота CPU не совпадали с одним режимом.
"""
import argparse
import csv
import gzip
import itertools
import json
import os
from pathlib import Path
import re
import statistics
import subprocess


def fields(line):
    return dict(re.findall(r"(\w+)=([^\s]+)", line))


def run_case(output, case, repeat, packets, cpu):
    build, logs, memory, window = case
    name = f"{build}-{logs}-{memory}-w{window}-r{repeat}"
    binary = output / ("bench-nolog" if build == "removed" else "bench-normal")
    log = output / f"{name}.application.log"
    env = dict(os.environ, UTUN_PACKET_CPU_LOG=str(log))
    result = subprocess.run(
        ["taskset", "-c", str(cpu), str(binary), str(packets), str(window), memory, logs],
        env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=180,
    )
    text = result.stdout + (log.read_text() if log.exists() else "")
    with gzip.open(output / f"{name}.log.gz", "wt") as archive:
        archive.write(text)
    if log.exists():
        log.unlink()
    if result.returncode or "PASS: all payloads" not in text:
        raise RuntimeError(f"{name}: exit={result.returncode}; inspect {name}.log.gz\n{text[-4000:]}")
    expected_logs = "removed" if build == "removed" else "present"
    if f"compiled_logs={expected_logs}" not in text:
        raise RuntimeError(f"{name}: expected compiled_logs={expected_logs}; check copied benchmark binaries")
    rows, control, current = [], {}, None
    for line in text.splitlines():
        if " CONTROL " in line:
            data = fields(line)
            if int(data["packets"]) == packets:
                control[int(data["size"])] = float(data["total_cpu_us_per_message"])
        elif " BENCH " in line:
            data = fields(line)
            current = dict(build=build, logs=logs, memory=memory, window=window, repeat=repeat,
                           name=data["name"], size=int(data["size"]), packets=int(data["packets"]),
                           profiled_cpu_us=float(data["total_cpu_us_per_message"]),
                           tx_packets=int(data["encrypt_packets"]), rx_packets=int(data["decrypt_packets"]),
                           stages={}, stage_calls={}, stage_intervals={}, stage_cpu_us_per_call={})
            if current["name"] == "data":
                current["control_cpu_us"] = control[current["size"]]
            rows.append(current)
        elif " STAGE " in line:
            data = fields(line)
            current["stages"][data["stage"]] = float(data["cpu_us_per_message"])
            current["stage_calls"][data["stage"]] = int(data["calls"])
            current["stage_intervals"][data["stage"]] = int(data.get("intervals", data["calls"]))
            current["stage_cpu_us_per_call"][data["stage"]] = float(data["cpu_us_per_call"])
        elif " LATENCY " in line:
            current["latency"] = {key: float(value) for key, value in fields(line).items()}
    print(f"PASS {name}", flush=True)
    return rows


def summarize(rows):
    groups = {}
    for row in rows:
        key = tuple(row[field] for field in ("build", "logs", "memory", "window", "name", "size"))
        groups.setdefault(key, []).append(row)
    summary = []
    for key, samples in groups.items():
        item = dict(zip(("build", "logs", "memory", "window", "name", "size"), key))
        item["repeats"] = len(samples)
        for field in ("control_cpu_us", "profiled_cpu_us"):
            if field not in samples[0]:
                continue
            values = [row[field] for row in samples]
            item[field] = statistics.median(values)
            item[field + "_min"] = min(values)
            item[field + "_max"] = max(values)
        for stage in samples[0]["stages"]:
            item[stage + "_us"] = statistics.median(row["stages"].get(stage, 0) for row in samples)
            # Один interval содержит примерно один вызов CPU-clock; сырые значения остаются рядом.
            item[stage + "_adjusted_us"] = statistics.median(max(0, row["stages"].get(stage, 0) -
                row.get("stage_intervals", row["stage_calls"]).get(stage, 0) *
                row["clock_read_ns"] / row["packets"] / 1000) for row in samples)
        if "latency" in samples[0]:
            for field in samples[0]["latency"]:
                item[field] = statistics.median(row["latency"][field] for row in samples)
        item["udp_per_message"] = statistics.median(row["tx_packets"] / row["packets"] for row in samples)
        item["init_per_packet_us"] = statistics.median(row["stage_cpu_us_per_call"].get("decrypt_init", 0) for row in samples)
        item["clock_read_ns"] = statistics.median(row["clock_read_ns"] for row in samples)
        summary.append(item)
    return summary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, default=Path("/tmp/utun-packet-cpu-results"))
    parser.add_argument("--packets", type=int, default=2000)
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--cpu", type=int, default=2)
    parser.add_argument("--summarize-only", action="store_true", help="пересчитать summary из сохранённых samples/log.gz")
    args = parser.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    rows = json.loads((args.output / "samples.json").read_text()) if args.summarize_only else []
    modes = [("normal", "off"), ("removed", "off"), ("normal", "info"), ("normal", "debug")]
    for repeat in range(0 if args.summarize_only else args.repeats):
        # Каждый набор mem/window сравнивается близко по времени; порядок сборок меняется между повторами.
        for memory, window in itertools.product(("checked", "libc"), (1, 32)):
            ordered = modes if repeat % 2 == 0 else list(reversed(modes))
            for build, logs in ordered:
                rows.extend(run_case(args.output, (build, logs, memory, window), repeat, args.packets, args.cpu))
                (args.output / "samples.json").write_text(json.dumps(rows, indent=2) + "\n")
    clocks = {}
    for row in rows:
        name = f"{row['build']}-{row['logs']}-{row['memory']}-w{row['window']}-r{row['repeat']}"
        if name not in clocks:
            with gzip.open(args.output / f"{name}.log.gz", "rt") as archive:
                clock_line = next(line for line in archive if " CLOCK " in line)
            clocks[name] = float(fields(clock_line)["thread_cpu_read_ns"])
        row["clock_read_ns"] = clocks[name]
    (args.output / "samples.json").write_text(json.dumps(rows, indent=2) + "\n")
    summary = summarize(rows)
    (args.output / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    columns = list(dict.fromkeys(key for item in summary for key in item))
    with (args.output / "summary.csv").open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=columns, lineterminator="\n")
        writer.writeheader()
        writer.writerows(summary)
    print(f"Saved {len(rows)} samples: {args.output / 'summary.csv'}")


if __name__ == "__main__":
    main()
