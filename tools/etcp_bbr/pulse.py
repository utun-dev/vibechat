#!/usr/bin/env python3
"""Отдельный замер импульсной пробы на UDP loopback. Не меняет BBR или протокол ETCP."""
import argparse
import csv
from itertools import product
import math
from pathlib import Path
import socket
from statistics import median, quantiles
import struct
import sys
from threading import Thread
import time


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests"))
from bench_etcp_rtt import cmd, configure_path


PAYLOAD = 1200
WIRE_BITS = (max(64, PAYLOAD + 28 + 18) + 20) * 8  # IPv4/UDP, Ethernet с FCS, преамбула и IFG. Фактический темп проверяется по меткам отправки.
HEADER = struct.Struct("!IQ")
TIMESTAMP = struct.Struct("@ll")
SO_TIMESTAMPNS = getattr(socket, "SO_TIMESTAMPNS", 35)  # Linux SO_TIMESTAMPNS_OLD
WARMUP = 3
USEFUL = 6
GAINS = (4, 3, 2, 1.5)


def choose_pulse(rtt_ms, jitter_ms, base_mbit, fixed=False):
    """Возвращает (множитель, пакеты) или None. Бюджет предполагает, что прежняя ставка ещё помещается."""
    if rtt_ms <= 30 or jitter_ms >= 10:
        return None
    packet_ms = WIRE_BITS / (1000 * base_mbit)
    budget_ms = 0.30 * rtt_ms - jitter_ms - packet_ms
    for gain in (2,) if fixed else GAINS:
        gap_ms = packet_ms / gain
        upper_ms = min(50, budget_ms / (gain - 1))
        if fixed:
            count = math.floor(50 / gap_ms)
            if upper_ms < 50 or count < WARMUP + USEFUL:
                continue
        else:
            # Между центрами троек должно быть не менее пяти шумовых интервалов:
            # тогда при ставке 1.2× от полосы сдвиг достигает порога различимости.
            useful_count = max(USEFUL, 3 + math.ceil(5 * max(0.5, jitter_ms) / gap_ms))
            count = WARMUP + useful_count
            if count * gap_ms > upper_ms:
                continue
        return gain, count
    return None


def shape_path(rtt_ms, limit_mbit, noise_ms):
    for side in (1, 2):
        delay = [f"{rtt_ms // 2}ms"] + ([f"{noise_ms}ms"] if noise_ms and side == 2 else [])
        cmd("tc", "qdisc", "change", "dev", "lo", "parent", f"1:{side}", "handle", f"{side}0:", "netem",
            "limit", "16384", "delay", *delay, "rate", f"{limit_mbit if side == 2 else 3}mbit")


def shape_bucket(rtt_ms, limit_mbit, bucket_kbytes):
    cmd("tc", "qdisc", "del", "dev", "lo", "parent", "1:2")
    cmd("tc", "qdisc", "add", "dev", "lo", "parent", "1:2", "handle", "20:", "tbf",
        "rate", f"{limit_mbit}mbit", "burst", str(bucket_kbytes * 1024), "limit", "524288")
    cmd("tc", "qdisc", "add", "dev", "lo", "parent", "20:1", "handle", "201:", "netem",
        "limit", "16384", "delay", f"{rtt_ms // 2}ms")


def realtime_offset_ns():
    """SO_TIMESTAMPNS даёт CLOCK_REALTIME. Возвращает смещение относительно часов отправителя."""
    pairs = []
    for _ in range(7):
        begin = time.monotonic_ns()
        wall = time.time_ns()
        end = time.monotonic_ns()
        pairs.append((end - begin, wall - (begin + end) // 2))
    return min(pairs)[1]


def capture(base_mbit, rtt_ms, gain=1, pulse_count=0):
    """Возвращает записи (seq, send_ns, delay_rel_ms, фаза, recv_ns) на общей монотонной шкале."""
    base_gap = round(WIRE_BITS * 1000 / base_mbit)
    pulse_gap = round(base_gap / gain)
    before = max(18, math.ceil(120_000_000 / base_gap))
    after = max(8, math.ceil(70_000_000 / base_gap))
    count = before + pulse_count + after
    readings = []
    errors = []
    clock_start = realtime_offset_ns()
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as receiver:
        sender.bind(("127.0.0.1", 0))
        receiver.bind(("127.0.0.2", 0))
        receiver.setsockopt(socket.SOL_SOCKET, SO_TIMESTAMPNS, 1)
        sender.connect(receiver.getsockname())
        receiver.settimeout((rtt_ms / 2 + 160) / 1000)

        def listen():
            try:
                while len(readings) < count:
                    msg, ancillary, _, _ = receiver.recvmsg(PAYLOAD, socket.CMSG_SPACE(TIMESTAMP.size))
                    cmsg = next((data for level, kind, data in ancillary if level == socket.SOL_SOCKET and kind == SO_TIMESTAMPNS), None)
                    if cmsg is None:
                        raise RuntimeError("В UDP нет метки приёма SO_TIMESTAMPNS")
                    seconds, nanos = TIMESTAMP.unpack(cmsg)
                    seq, send_ns = HEADER.unpack_from(msg)
                    readings.append((seq, send_ns, seconds * 1_000_000_000 + nanos))
            except socket.timeout:
                pass
            except (OSError, RuntimeError, struct.error) as error:
                errors.append(error)

        thread = Thread(target=listen)
        thread.start()
        payload = bytearray(PAYLOAD)
        due = time.monotonic_ns()
        for seq in range(count):
            pulse = before <= seq < before + pulse_count
            gap = pulse_gap if pulse else base_gap
            if seq:
                due += gap
                wait = due - time.monotonic_ns()
                if wait > 0:
                    time.sleep(wait / 1e9)
            sent_ns = time.monotonic_ns()
            HEADER.pack_into(payload, 0, seq, sent_ns)
            sender.send(payload)
            # Не догонять расписание почти одновременной отправкой после вытеснения процесса.
            due = max(due, sent_ns - gap // 5)
        thread.join()
    if errors:
        raise errors[0]
    if not readings:
        return [], count, 0
    clock_end = realtime_offset_ns()
    if abs(clock_end - clock_start) > 500_000:
        raise RuntimeError("Часы CLOCK_REALTIME сдвинулись более чем на 0,5 мс во время замера")
    offset = (clock_start + clock_end) // 2
    raw_offset = readings[0][2] - readings[0][1]
    reorder = sum(b[0] < a[0] for a, b in zip(readings, readings[1:]))
    points = [(seq, sent, (received - sent - raw_offset) / 1e6,
               "before" if seq < before else "pulse" if seq < before + pulse_count else "after", received - offset)
              for seq, sent, received in sorted(readings)]
    return points, count - len(points), reorder


def spread(values):
    if len(values) < 10:
        return math.inf
    deciles = quantiles(values, n=10, method="inclusive")
    return deciles[-1] - deciles[0]


def analyze(points, lost, reordered, jitter_ms, base, gain):
    pre = [row for row in points if row[3] == "before"]
    burst = [row for row in points if row[3] == "pulse"]
    tail = [row for row in points if row[3] == "after"]
    baseline = median([row[2] for row in pre]) if pre else 0
    peak = max([0] + [row[2] - baseline for row in burst + tail])
    measures = dict(verdict="inconclusive", peak_ms=round(peak, 3), lost=lost, reordered=reordered,
                    swing_ms=None, tail_ms=None, send_mbit=None, limit_hint_mbit=None, test_floor_mbit=None, packet_count=len(burst))
    useful = burst[WARMUP:]
    if lost or len(useful) < USEFUL or len(tail) < 3 or len(pre) < 10:
        return measures

    left = min(3, len(useful) // 2)
    shift = median([x[2] for x in useful[-left:]]) - median([x[2] for x in useful[:left]])
    tail_ms = median([x[2] for x in tail[:3]]) - baseline
    tx_ns = useful[-1][1] - useful[0][1]
    actual_send = (len(useful) - 1) * WIRE_BITS * 1000 / tx_ns
    threshold = max(0.5, jitter_ms)
    elapsed_ms = (median([x[1] for x in useful[-left:]]) - median([x[1] for x in useful[:left]])) / 1e6
    verdict = "inconclusive"
    cap = None
    if actual_send >= base * gain * 0.90:
        if shift > threshold and tail_ms > threshold:
            verdict = "compressed"
            # Оценка границы, не обещание полосы. Отсчёт между центрами головы/хвоста.
            cap = actual_send * elapsed_ms / (elapsed_ms + shift)
        elif abs(shift) <= threshold and abs(tail_ms) <= threshold and not reordered:
            verdict = "no-signal"
    return dict(measures, verdict=verdict, swing_ms=round(shift, 3), tail_ms=round(tail_ms, 3),
                send_mbit=round(actual_send, 3), limit_hint_mbit=round(cap, 3) if cap is not None else None,
                test_floor_mbit=round(actual_send * elapsed_ms / (elapsed_ms + threshold), 3))


def save_csv(path, rows):
    keys = list(dict.fromkeys(key for row in rows for key in row))
    with path.open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=keys)
        writer.writeheader()
        writer.writerows(rows)


def plot_examples(out, examples, bucket_kbytes):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    cases = list(product((0, 3), (3, 5, 15))) if not bucket_kbytes else [(0, 3), (0, 5)]
    nrows, ncols = (2, 3) if not bucket_kbytes else (1, 2)
    fig, grid = plt.subplots(nrows, ncols, figsize=(4 * ncols, 3 * nrows + 0.4), squeeze=False, sharey=True, constrained_layout=True)
    for (noise, limit), ax in zip(cases, grid.flat):
        for mode, points, gain, result in examples.get((noise, limit), []):
            base = [p for p in points if p[3] == "before"]
            burst = [p for p in points if p[3] == "pulse"]
            if not base or not burst:
                continue
            t0, d0 = burst[0][1], median(p[2] for p in base)
            times = [(p[1] - t0) / 1e6 for p in points]
            duration = (burst[-1][1] - t0) / 1e6
            y = [p[2] - d0 for p in points]
            curve, = ax.plot(times, y, marker=".", lw=1.2, label=f"{mode}, {gain:g}× · {result}")
            ax.axvspan(0, duration, color=curve.get_color(), alpha=0.07)
        ax.axhline(60, color="0.35", ls=":", lw=0.9)
        ax.set(title=f"Шейпер {limit} Мбит/с, шум netem {noise} мс", xlim=(-12, 106))
        if ax.lines and ax.get_legend_handles_labels()[0]:
            ax.legend(fontsize=8, loc="upper right")
    for axes in grid:
        axes[0].set_ylabel("Добавка прямой задержки, мс")
    for ax in grid[-1]:
        ax.set_xlabel("От начала импульса, мс")
    net = f" · TBF {bucket_kbytes} КиБ" if bucket_kbytes else ""
    fig.suptitle(f"Импульс UDP{net} · базовая ставка 3 Мбит/с, RTT 200 мс · заливка — длительность")
    fig.savefig(out / "pulse-delays.png", dpi=150)
    plt.close(fig)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--bucket-kbytes", type=int, default=0, help="Дополнительный опыт с TBF вместо ровного шейпера")
    args = parser.parse_args()
    if args.repeats < 1 or args.bucket_kbytes < 0:
        parser.error("--repeats должен быть положительным, --bucket-kbytes неотрицательным")
    args.out.mkdir(parents=True, exist_ok=False)
    configure_path(100, 3)
    results, samples, examples = [], [], {}
    conditions = ([((200, 3), 0)] if args.bucket_kbytes else product(((40, 3), (40, 12), (100, 3), (200, 3)), (0, 3, 8)))
    for (rtt, base), noise in conditions:
        for limit in ((3, 5) if args.bucket_kbytes else (base, base * 5 // 3, base * 5)):
            if args.bucket_kbytes:
                shape_bucket(rtt, limit, args.bucket_kbytes)
            else:
                shape_path(rtt, limit, noise)
            baseline, lost, _ = capture(base, rtt)
            jitter = spread([row[2] for row in baseline]) if not lost else math.inf
            for mode in ("fixed", "adaptive"):
                planned = choose_pulse(rtt, jitter, base, fixed=mode == "fixed")
                for repeat in range(1, args.repeats + 1):
                    run = dict(rtt_ms=rtt, base_mbit=base, link_mbit=limit, netem_noise_ms=noise, bucket_kbytes=args.bucket_kbytes,
                               jitter_ms=round(jitter, 3), mode=mode, repeat=repeat)
                    if planned is None:
                        reason = "jitter-or-loss" if jitter >= 10 else "queue-budget-or-sample-count"
                        results.append(dict(run, verdict="skipped", reason=reason))
                        continue
                    gain, count = planned
                    points, missing, reordered = capture(base, rtt, gain, count)
                    out = analyze(points, missing, reordered, jitter, base, gain)
                    label = f"{rtt}-{base}-{limit}-{noise}-{mode}-{repeat}"
                    results.append(dict(run, gain=gain, probe_ms=round(count * WIRE_BITS / (1000 * base * gain), 3),
                                        actual_tx_ms=round((max(p[1] for p in points if p[3] == "pulse") -
                                        min(p[1] for p in points if p[3] == "pulse")) / 1e6, 3)
                                        if any(p[3] == "pulse" for p in points) else None, **out))
                    for seq, sent, delay, part, received in points:
                        samples.append(dict(trial=label, seq=seq, send_ns=sent, recv_ns=received, delay_rel_ms=round(delay, 4), part=part))
                    if rtt == 200 and base == 3 and repeat == 1:
                        examples.setdefault((noise, limit), []).append((mode, points, gain, out["verdict"]))
            print(f"RTT={rtt} base={base} cap={limit} noise={noise} measured_jitter={jitter:.2f}", flush=True)
        save_csv(args.out / "pulse-trials.csv", results)
    save_csv(args.out / "pulse-samples.csv", samples)
    plot_examples(args.out, examples, args.bucket_kbytes)


if __name__ == "__main__":
    main()
