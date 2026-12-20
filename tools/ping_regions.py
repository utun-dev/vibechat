#!/usr/bin/env python3
"""Замерить RTT, джиттер и потери для публичных IPv4 в Бразилии, Европе и США (Linux / FreeBSD)."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import math
import os
import re
import shutil
from statistics import fmean
import subprocess
import sys


PPS = 50
DURATION = 10
COUNT = PPS * DURATION
TARGETS = (
    ("BR", "Rio de Janeiro / EdgeUno", "200.25.52.114"),
    ("BR", "Rio de Janeiro / TIM", "186.229.124.49"),
    ("BR", "Rio de Janeiro / Mundivox", "200.201.178.18"),
    ("BR", "Sao Paulo / Vultr", "216.238.98.118"),
    ("BR", "Sao Paulo / DataPacket", "138.199.4.1"),
    ("BR", "Sao Paulo / EDGOO", "146.19.95.34"),
    ("EU", "Amsterdam", "139.64.166.166"),
    ("EU", "Frankfurt", "108.61.210.117"),
    ("EU", "London", "142.202.51.166"),
    ("EU", "Paris", "139.64.167.166"),
    ("EU", "Madrid", "172.111.37.166"),
    ("EU", "Stockholm", "70.34.194.86"),
    ("EU", "Warsaw", "70.34.242.24"),
    ("EU", "Bucharest", "82.117.255.25"),
    ("US", "New York", "142.202.48.166"),
    ("US", "Ashburn", "142.202.49.166"),
    ("US", "Miami", "162.251.62.166"),
    ("US", "Chicago", "162.251.60.166"),
    ("US", "Dallas", "167.88.62.166"),
    ("US", "Denver", "139.64.164.166"),
    ("US", "Los Angeles", "162.251.63.166"),
    ("US", "Seattle", "142.202.50.166"),
)
COUNTERS = re.compile(r"(?m)^(\d+) packets transmitted, (\d+)(?: packets?)? received\b")
REPLY = re.compile(r"icmp_seq=(\d+)\b[^\n]*\btime[=<]([\d.]+)\s+ms")


def metrics(stdout):
    """Вернуть RX, средний RTT, p95 и джиттер либо сообщить о неполном замере."""
    counters = COUNTERS.search(stdout)
    if not counters:
        raise ValueError("нет итоговых счётчиков ping")
    sent, received = map(int, counters.groups())
    if sent != COUNT or not 0 <= received <= sent:
        raise ValueError(f"ожидалось {COUNT} отправленных запросов, получены счётчики TX={sent} RX={received}")
    if not received:
        return 0, None, None, None

    by_seq = {}
    for seq, rtt in REPLY.findall(stdout):
        by_seq.setdefault(int(seq), float(rtt))
    if len(by_seq) != received:
        raise ValueError(f"разобрано {len(by_seq)} уникальных ответов, в сводке ping указано {received}")

    samples = sorted(by_seq.values())
    p95 = samples[math.ceil(0.95 * received) - 1]
    # Считаем в порядке отправки. Пропуски не склеиваем, дубликаты не учитываем.
    steps = [abs(rtt - by_seq[seq - 1]) for seq, rtt in by_seq.items() if seq - 1 in by_seq]
    return received, fmean(samples), p95, fmean(steps) if steps else None


def measure(target, ping_cmd, env):
    region, city, ip = target
    print(f"[START] {region} {city} ({ip})", file=sys.stderr, flush=True)
    result = None
    try:
        result = subprocess.run([*ping_cmd, "-c", str(COUNT), ip], capture_output=True, text=True, env=env, timeout=DURATION + 8)
        if result.returncode not in (0, 1):
            raise ValueError(f"ping завершился с кодом {result.returncode}")
        received, avg, p95, jitter = metrics(result.stdout)
    except (OSError, subprocess.TimeoutExpired, ValueError) as exc:
        detail = f" ({result.stderr.strip()})" if result and result.stderr.strip() else ""
        print(f"[ERROR] {city} ({ip}) — {exc}{detail}", file=sys.stderr, flush=True)
        return (*target, "--", "--", "--", "--", "ERROR"), False

    lost = COUNT - received
    if lost:
        print(f"[WARN] {city} ({ip}) — нет ответа на {lost}/{COUNT} ICMP-запросов", file=sys.stderr, flush=True)
    values = tuple("--" if value is None else f"{value:.2f}" for value in (avg, p95, jitter))
    return (*target, *values, f"{100 * lost / COUNT:.1f}%", f"{received}/{COUNT}"), True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--jobs", type=int, default=1, help="число одновременных адресов (по умолчанию 1)")
    args = parser.parse_args()
    if not 1 <= args.jobs <= len(TARGETS):
        parser.error(f"--jobs должен быть в диапазоне 1–{len(TARGETS)}")
    ping = shutil.which("ping")
    is_freebsd = sys.platform.startswith("freebsd")
    if not ping or not (sys.platform == "linux" or is_freebsd):
        parser.error("требуется Linux с iputils ping или FreeBSD со штатным ping")

    env = dict(os.environ, LC_ALL="C")
    ping_cmd = [ping, "-4", "-n", "-i", f"{1 / PPS:.2f}"]
    try:
        if is_freebsd:
            # У FreeBSD -W подавляет печать поздних ответов. Общий дедлайн оставляет их в выборке.
            ping_cmd.extend(("-t", str(DURATION + 2)))
        else:
            ping_cmd.extend(("-W", "2"))
            help_result = subprocess.run([ping, "-h"], capture_output=True, text=True, env=env, timeout=3)
            if re.search(r"(?m)^\s+-3\s", help_result.stdout + help_result.stderr):
                ping_cmd.append("-3")
            else:
                print("[INFO] ping без -3, точность RTT ограничена форматом строк ответов", file=sys.stderr, flush=True)
        probe = subprocess.run([*ping_cmd, "-c", "2", "127.0.0.1"], capture_output=True, text=True, env=env, timeout=4)
    except (OSError, subprocess.TimeoutExpired) as exc:
        parser.error(f"не удалось проверить ping: {exc}")
    if probe.returncode:
        hint = " На FreeBSD для интервала 20 мс запустите скрипт от root." if is_freebsd and os.geteuid() != 0 else ""
        parser.error(f"проверка ICMP на 127.0.0.1 не прошла ({probe.stderr.strip() or probe.stdout.strip()}).{hint}")

    print(f"[INFO] {len(TARGETS)} адресов, {COUNT} пакетов за ~{DURATION} с на адрес, {PPS} pps, "
          f"одновременно до {args.jobs}", file=sys.stderr, flush=True)
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        try:
            results = list(pool.map(lambda target: measure(target, ping_cmd, env), TARGETS))
        except KeyboardInterrupt:
            pool.shutdown(wait=False, cancel_futures=True)
            print("[WARN] Замер прерван", file=sys.stderr, flush=True)
            return 130

    rows = [("REG", "LOCATION", "IPv4", "RTT avg ms", "RTT p95 ms", "Jitter ms", "Loss", "RX/TX")]
    rows.extend(row for row, _ in results)
    widths = [max(map(len, column)) for column in zip(*rows)]
    for idx, row in enumerate(rows):
        print("  ".join(value.ljust(width) if i < 3 else value.rjust(width) for i, (value, width) in enumerate(zip(row, widths))))
        if idx == 0:
            print("  ".join("-" * width for width in widths))
    return 0 if all(ok for _, ok in results) else 1


if __name__ == "__main__":
    sys.exit(main())
