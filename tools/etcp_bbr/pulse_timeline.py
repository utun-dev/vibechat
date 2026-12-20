#!/usr/bin/env python3
"""Сравнение одинаковых UDP-импульсов с общей шкалой передачи и приёма."""
import argparse
from pathlib import Path
from statistics import median

from pulse import WIRE_BITS, analyze, capture, configure_path, save_csv, shape_bucket


RTT_MS, BASE_MBIT, GAIN = 200, 3, 4
CASES = (
    ("flat", "Ровный шейпер · 3 Мбит/с", 0, 10),
    ("bucket", "TBF · 3 Мбит/с, 32 КиБ", 32, 10),
    ("bucket-long", "TBF · длинный контроль", 32, 54),
)


def draw(out, series):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    import numpy as np

    fig, axes = plt.subplots(2, 3, figsize=(15, 6), sharex=True, sharey="row", constrained_layout=True)
    for col, (title, points, peak) in enumerate(series):
        pulse = [row for row in points if row[3] == "pulse"]
        start = pulse[0][1]
        tx = np.array([(row[1] - start) / 1e6 for row in points])
        rx = np.array([(row[4] - start) / 1e6 for row in points])
        rx_order = np.argsort(rx)
        planned_ms = len(pulse) * WIRE_BITS / (BASE_MBIT * GAIN * 1000)
        sent_range = (0, (pulse[-1][1] - start) / 1e6)
        received_range = ((pulse[0][4] - start) / 1e6, (pulse[-1][4] - start) / 1e6)
        # Скорость между соседними пакетами, без скользящего окна, которое сгладило бы короткий импульс.
        tx_mbit = WIRE_BITS / (1000 * np.diff(tx))
        rx_mbit = WIRE_BITS / (1000 * np.diff(rx[rx_order]))
        axes[0, col].stairs(tx_mbit, tx, color="#167796", label="TX · по вызовам send", lw=1.6)
        axes[0, col].stairs(rx_mbit, rx[rx_order], color="#d87932", label="RX · по приходу в ядро", lw=1.6)
        axes[0, col].axhline(BASE_MBIT, color=".44", ls=":", lw=0.8)
        axes[0, col].set_title(f"{title}\n4× на {planned_ms:.1f} мс")
        base_delay = median((row[4] - row[1]) / 1e6 for row in points if row[3] == "before")
        delay = (rx - tx) - base_delay
        is_pulse = np.array([row[3] == "pulse" for row in points])
        axes[1, col].plot(rx[rx_order], delay[rx_order], color="#7b4499", lw=1.15, alpha=.72)
        axes[1, col].scatter(rx[is_pulse], delay[is_pulse], s=14, color="#7b4499", label="Пакеты импульса")
        axes[1, col].text(0.03, .92, f"Пик +{peak:.1f} мс", transform=axes[1, col].transAxes, color="#7b4499", va="top")
        axes[1, col].set_xlabel("Общее время от первой отправки импульса, мс")
        for ax in axes[:, col]:
            ax.axvspan(*sent_range, color="#167796", alpha=.13)
            ax.axvspan(*received_range, color="#d87932", alpha=.13)
            ax.set_xlim(-12, 226)
            ax.grid(alpha=.21)
    axes[0, 0].set_ylabel("Скорость, Мбит/с")
    axes[0, 0].set_ylim(0, 17)
    axes[0, 0].legend(loc="upper left", fontsize=8)
    axes[1, 0].set_ylabel("Добавочная задержка DATA при приёме, мс")
    axes[1, 0].legend(loc="upper center", fontsize=8)
    fig.suptitle("Одинаковая шкала TX и RX · RTT 200 мс · голубая заливка — отправка, оранжевая — приём")
    fig.savefig(out, dpi=155)
    plt.close(fig)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("--repeats", type=int, default=3)
    args = parser.parse_args()
    if args.repeats < 1:
        parser.error("--repeats должен быть положительным")
    args.out.mkdir(parents=True, exist_ok=False)
    configure_path(RTT_MS // 2, BASE_MBIT)
    series, samples, trials = [], [], []
    for key, title, bucket, count in CASES:
        runs = []
        for repeat in range(1, args.repeats + 1):
            if bucket:
                # Перед каждым импульсом восстанавливаем известный начальный кредит TBF.
                shape_bucket(RTT_MS, BASE_MBIT, bucket)
            points, lost, reordered = capture(BASE_MBIT, RTT_MS, GAIN, count)
            if lost or reordered:
                raise RuntimeError(f"{key} #{repeat}: потеряно {lost}, переставлено {reordered} пакетов")
            result = analyze(points, lost, reordered, 0.5, BASE_MBIT, GAIN)
            burst = [row for row in points if row[3] == "pulse"]
            ns_tx = burst[-1][1] - burst[0][1]
            ns_rx = burst[-1][4] - burst[0][4]
            trials.append(dict(case=key, repeat=repeat, tx_span_ms=ns_tx / 1e6, rx_span_ms=ns_rx / 1e6,
                               rx_mbit=(len(burst) - 1) * WIRE_BITS * 1000 / ns_rx, **result))
            samples.extend(dict(case=key, repeat=repeat, seq=seq, part=part, send_ns=tx, recv_ns=rx)
                           for seq, tx, _, part, rx in points)
            runs.append((result["peak_ms"], points))
        middle = median(peak for peak, _ in runs)
        peak, chosen = min(runs, key=lambda run: abs(run[0] - middle))
        series.append((title, chosen, peak))
        print(f"{key}: медианный пик задержки +{middle:.2f} мс, {len(runs)} прогона без потерь", flush=True)
    save_csv(args.out / "timeline-samples.csv", samples)
    save_csv(args.out / "timeline-trials.csv", trials)
    draw(args.out / "pulse-timeline.png", series)


if __name__ == "__main__":
    main()
