#!/usr/bin/env python3
"""Сравнить оценки разброса RTT или relTT на одних и тех же ACK из UTUN_MULTIPATH_ATTEMPTS."""

import argparse
import csv
import sys
from collections import defaultdict, deque


def estimates(samples, rel_tt):
    """Воспроизводим порядок обработки ACK. При старте используем уже полученную часть окна."""
    window = deque(maxlen=20)
    means = deque(maxlen=10)
    srtt = jitter = ema10 = ema20 = 0
    for index, (_, value) in enumerate(samples):
        window.append(value)
        last = list(window)[-10:]
        means.append(sum(last) / len(last))
        span = max(last) - min(last)
        ordered = sorted(window)
        trimmed = ordered[-2] - ordered[1] if len(window) > 10 else span
        ema10 = span if index < 2 else (3 * ema10 + span) / 4
        ema20 = trimmed if index < 10 else (3 * ema20 + trimmed) / 4
        row = dict(mean10_range=max(means) - min(means), range10=span, ema10=ema10, trim20=trimmed, ema20=ema20)
        if not rel_tt:
            # В ETCP отклонение считается от предыдущего SRTT. Целочисленное деление в C округляет к нулю.
            if not index:
                srtt, jitter = value, value // 2
            else:
                delta = value - srtt
                jitter += int((abs(delta) - jitter) / 4)
                srtt += int(delta / 8)
            row["twice_ewma"] = 2 * jitter
        yield row


def spread(values):
    """P90 − P10, линейная интерполяция рангов."""
    ordered = sorted(values)

    def percentile(q):
        i, fraction = divmod((len(ordered) - 1) * q, 10)
        return ordered[i] + fraction * (ordered[i + 1] - ordered[i]) / 10

    return percentile(9) - percentile(1)


def compare(samples, rel_tt):
    """Для прогноза используем только прошлые ACK, для проверки — полную следующую секунду."""
    seconds = defaultdict(list)
    start = samples[0][0]
    for when, value in samples:
        seconds[(when - start) // 1000000].append(value)
    last = max(seconds)
    reference = {s: spread(values) for s, values in seconds.items() if s < last and len(values) >= 20}
    early = [value for s, values in seconds.items() if 2 <= s < 6 for value in values]
    if len(early) < 20 or len(samples) < 21:
        return
    early_ref = spread(early)
    errors, startup = defaultdict(float), defaultdict(float)
    count = total = 0
    for i, ((when, _), row) in enumerate(zip(samples, estimates(samples, rel_tt))):
        if 1 <= i <= 20:
            for name, value in row.items():
                startup[name] += abs(value - early_ref)
        second = (when - start) // 1000000
        if second < 2 or second + 1 not in reference:
            continue
        target = reference[second + 1]
        count += 1
        total += target
        for name, value in row.items():
            errors[name] += abs(value - target)
    for name, error in errors.items():
        yield name, count, round(total / count, 2), round(error / count, 2), round(startup[name] / 20, 2)


def read_samples(rows, rel_tt, line_kbps=None):
    """Для сравнения вычитаем время самого кадра по темпу при отправке и по известной полосе стенда."""
    groups = defaultdict(list)
    sent = {}
    metric = "relTT" if rel_tt else "RTT"
    for r in rows:
        key = (r["case"], r["trial"], r["side"], r["path"])
        attempt = (*key, r["attempt"], r["tx_us"])
        if line_kbps and r["event"] == "tx":
            sent[attempt] = int(r["line_bytes"]), int(r["safe_Bps"])
        if r["event"] != "ack" or not 0 < int(r["rtt_us"]) < 2**32 - 1:
            continue
        value = int(r["peer_rx_us"]) - int(r["tx_us"]) if rel_tt else int(r["rtt_us"])
        when = int(r["ack_us"])
        if line_kbps:
            size, rate = sent.pop(attempt, (0, 0))
            if not size or not rate:
                raise ValueError(f"Нет размера DATA или опорного темпа для ACK {attempt}")
            groups[(*key, metric+"_safe")].append((when, value - size*1000000//rate))
            groups[(*key, metric+"_line")].append((when, value - size*8000//line_kbps))
        groups[(*key, metric)].append((when, value))
    return groups


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("attempts", type=argparse.FileType("r", encoding="utf-8"))
    parser.add_argument("--rel-tt", action="store_true", help="измерять разброс peer_rx_us − tx_us вместо RTT")
    parser.add_argument("--line-kbps", type=int, help="Сравнить влияние размера DATA на одном пути постоянной полосы, кбит/с")
    args = parser.parse_args()
    if args.line_kbps is not None and args.line_kbps <= 0:
        parser.error("Нужна положительная полоса")
    try:
        with args.attempts as source:
            groups = read_samples(csv.DictReader(source), args.rel_tt, args.line_kbps)
    except (OSError, KeyError, TypeError, ValueError, csv.Error) as error:
        parser.error(f"Ошибка чтения {args.attempts.name} — {error}")
    output = csv.writer(sys.stdout, lineterminator="\n")
    output.writerow(("case", "trial", "side", "path", "metric", "method", "samples", "reference_us", "mae_us", "startup_mae_us"))
    reported = 0
    for key, samples in groups.items():
        for result in compare(samples, args.rel_tt):
            output.writerow((*key, *result))
            reported += 1
    if not reported:
        parser.error("Недостаточно ACK для оценки разброса по полным секундам")


if __name__ == "__main__":
    main()
