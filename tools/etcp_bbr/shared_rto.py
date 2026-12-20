#!/usr/bin/env python3
"""RTO независимых UDP-соединений на общих входе и выходе. Запуск через unshare -Urn."""
import argparse
from collections import Counter
import csv
import hashlib
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tests"))
from bench_etcp_rtt import ADDR, BENCH, accidental_drops, cmd, configure_path, network_snapshot


# Исходящие и встречные соединения, размер встречного сообщения, окно в сообщениях.
PROFILES = {
    "control": (1, 0, 264, 4),
    "media": (6, 19, 264, 4),
    "stress": (32, 32, 1024, 8),
    "bulk": (32, 32, 4096, 8),
    "short": (32, 32, 264, 8),
}


def shape(kbps):
    cmd("tc", "qdisc", "add", "dev", "lo", "root", "handle", "1:", "prio", "bands", "2", "priomap", *(["0"] * 16))
    for i, addr in enumerate(ADDR, 1):
        cmd("tc", "qdisc", "add", "dev", "lo", "parent", f"1:{i}", "handle", f"{i}0:",
            "tbf", "rate", f"{kbps}kbit", "burst", "8kb", "limit", "96mb")
        cmd("tc", "filter", "add", "dev", "lo", "parent", "1:", "protocol", "ip", "pref", str(i),
            "u32", "match", "ip", "dst", f"{addr}/32", "flowid", f"1:{i}")


def measure(path):
    with path.open() as f:
        rows = csv.DictReader(f)
        first = next(rows)
        last = first
        for row in rows:
            last = row

    def delta(key):
        return int(last[key]) - int(first[key])

    # Не смешиваем потерю подтверждения физической попытки с ожиданием самой DATA.
    with path.with_suffix(".csv.rto").open() as f:
        pending = Counter(int(row["seq"]) for row in csv.DictReader(f) if row["logical_acked"] == "0")
    if sum(pending.values()) != delta("rto") - delta("rto_logical_acked"):
        raise ValueError(f"{path}: RTO events disagree with counters")
    if delta("resets") or delta("reinit") or not delta("data_attempts"):
        raise ValueError(f"{path}: reset, reinit or no DATA")
    peak_seq, peak_count = pending.most_common(1)[0] if pending else (0, 0)
    return dict(flow=path.stem, start_ns=int(first["clock_origin_ns"]), duration_ns=int(last["time_ns"]),
                delivered=delta("app_rx_bytes"), attempts=delta("data_attempts"), retries=delta("retries_sent"),
                pending_rto=sum(pending.values()), peak_rto=peak_count, rto_seq=peak_seq, acked_rto=delta("rto_logical_acked"),
                gap=delta("gap_losses"), max_attempt=int(last["max_attempt"]), peak_seq=int(last["peak_seq"]))


def wait_marker(jobs, marker, seconds):
    deadline = time.monotonic() + seconds
    pending = jobs.copy()
    while pending:
        for name, proc in list(pending.items()):
            if marker in Path(name + ".log").read_bytes():
                del pending[name]
            elif proc.poll() is not None or time.monotonic() > deadline:
                raise RuntimeError(f"{name}: missing {marker}, exit={proc.poll()}, see {name}.log")
        time.sleep(0.005)


def run(args, jobs):
    configure_path(0, 0)
    gate = Path("start").resolve()
    env = {k: v for k, v in os.environ.items() if not k.startswith("UTUN_BENCH_")}
    env["UTUN_BENCH_GATE"] = str(gate)
    env["UTUN_BENCH_ETCP_INFO"] = "1"
    for direction, count, size, window in (("out", args.outgoing, 4096, 8), ("in", args.incoming, args.size, args.window)):
        if direction == "in":
            env["UTUN_BENCH_REVERSE"] = "1"
        for i in range(count):
            name = f"{direction}{i+1:02}"
            with open(name+".log", "w") as log:
                jobs[name] = subprocess.Popen([BENCH, "0", str(size), str(window), str(args.seconds), "0", name+".csv"],
                                              env=env, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
    wait_marker(jobs, b"BENCH ready", 8)
    shape(args.kbps)
    initial = network_snapshot()
    gate.touch()
    wait_marker(jobs, b"BENCH drain", args.seconds+3)
    loaded = network_snapshot()
    # Меняем скорость без удаления очередей только после последнего замера всех пар.
    for i in (1, 2):
        cmd("tc", "qdisc", "change", "dev", "lo", "parent", f"1:{i}", "handle", f"{i}0:",
            "tbf", "rate", "100mbit", "burst", "128kb", "limit", "96mb")
    deadline = time.monotonic()+32
    for name, proc in jobs.items():
        if proc.wait(timeout=max(0, deadline-time.monotonic())):
            raise RuntimeError(f"Delivery check failed, see {name}.log")
    final = network_snapshot()
    drops = accidental_drops(initial, final)
    Path("network.json").write_text(json.dumps(dict(initial=initial, loaded=loaded, final=final, drops=drops), indent=2))
    rates = [row["options"]["rate"] for row in loaded["qdisc"] if row["kind"] == "tbf"]
    if rates != [125 * args.kbps] * 2:
        raise RuntimeError(f"Unexpected TBF rates in bytes/s: {rates}")
    if any(v for group in drops.values() for v in group.values()):
        raise RuntimeError(f"Unexpected drops: {drops}")
    rows = [measure(Path(name+".csv")) for name in jobs]
    with open("flows.csv", "w") as f:
        w = csv.DictWriter(f, fieldnames=rows[0])
        w.writeheader()
        w.writerows(rows)
    peak = max(rows, key=lambda r: r["max_attempt"])
    rto = max(rows, key=lambda r: r["peak_rto"])
    starts = [r["start_ns"] for r in rows]
    total = {k: sum(r[k] for r in rows) for k in ("attempts", "retries", "pending_rto", "acked_rto", "gap", "delivered")}
    total.update(peak_rto=rto["peak_rto"], rto_flow=rto["flow"], rto_seq=rto["rto_seq"],
                 max_attempt=peak["max_attempt"], flow=peak["flow"], seq=peak["peak_seq"],
                 retry_pct=round(100*total["retries"]/total["attempts"], 2), skew_ms=round((max(starts)-min(starts))/1e6, 3))
    print(json.dumps(total), flush=True)
    report = dict(settings=vars(args), bench_sha256=hashlib.sha256(BENCH.read_bytes()).hexdigest(), **total)
    Path("result.json").write_text(json.dumps(report, default=str, indent=2))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("--profile", choices=PROFILES, default="media")
    parser.add_argument("--outgoing", type=int, help="Потоки с сообщениями по 4096 байт")
    parser.add_argument("--incoming", type=int, help="Встречные потоки")
    parser.add_argument("--size", type=int, help="Байты во встречном сообщении")
    parser.add_argument("--window", type=int, help="Окно встречного приложения в сообщениях")
    parser.add_argument("--kbps", type=int, default=1000)
    parser.add_argument("--seconds", type=int, default=5)
    args = parser.parse_args()
    for key, value in zip(("outgoing", "incoming", "size", "window"), PROFILES[args.profile]):
        if getattr(args, key) is None:
            setattr(args, key, value)
    if not (0 <= min(args.outgoing, args.incoming) and 1 <= args.outgoing+args.incoming <= 64
            and 5 <= args.size <= 8192 and 1 <= args.window <= 256 and 1 <= args.seconds <= 60 and 1 <= args.kbps <= 100000):
        parser.error("invalid shared RTO profile")
    args.out = args.out.resolve()
    args.out.mkdir(parents=True, exist_ok=False)
    os.chdir(args.out)
    jobs = {}
    try:
        run(args, jobs)
    finally:
        for proc in jobs.values():
            if proc.poll() is None:
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
            proc.wait()


if __name__ == "__main__":
    main()
