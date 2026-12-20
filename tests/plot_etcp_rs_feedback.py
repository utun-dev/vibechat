#!/usr/bin/env python3
"""График реальных отчётов RS, goodput и пауз из bench_etcp_rtt.py."""
import argparse
import csv
import json
from pathlib import Path

import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
from matplotlib.backends.backend_pdf import PdfPages
from matplotlib.lines import Line2D
from matplotlib.ticker import FixedLocator, FuncFormatter, MaxNLocator
import numpy as np

from bench_etcp_rtt import NS, event_rows, read_samples, trial_metrics


GREEN = '#037364'
BLUE = '#2866aa'
GRAY = '#75869a'
ORANGE = '#c4651e'
RED = '#a8324b'
PURPLE = '#68519a'
DARK = '#172d46'


def load(path):
    info = json.loads((path / 'trial.json').read_text())
    trial_metrics(path, np)  # Проверка payload, счётчиков потерь ядра и отсутствия reset.
    data = read_samples(path / 'samples.csv', np)
    t = data['time_ns'] / NS
    stop = info['clean_seconds'] + info['loss_seconds']
    split = info['loss_on_s']
    events = list(event_rows(path / 'samples.csv.pauses', data['clock_origin_ns'][0], stop))
    pauses = [(a, b, ms) for kind, _, a, b, ms in events if kind == 'app' and b >= split]
    retries = [(b, ms) for kind, cause, _, b, ms in events if kind == 'ordered' and cause == 'retry' and b >= split and ms >= 20]
    return info, data, t, split, stop, pauses, retries


def format_time(t, _):
    sec = round(t)
    return f'{sec // 60:02d}:{sec % 60:02d}'


def goodput_curve(data, t, stop):
    t1 = t[(t >= 1) & (t <= stop)]
    return t1, (np.interp(t1, t, data['app_rx_bytes']) - np.interp(t1 - 1, t, data['app_rx_bytes'])) * 8e-6


def summarize(name, run):
    info, d, t, split, stop, pauses, retries = run
    last = -1
    delta = lambda key: float(np.interp(stop, t, d[key]) - np.interp(split, t, d[key]))
    total = int(d['rs_reports'][last])
    failed = int(d['rs_failed'][last])
    row = dict(run=name, seed=info['seed'], loss_forward_percent=info['loss']['fwd']['percent'],
               loss_reverse_percent=info['loss']['rev']['percent'], sent_complete=int(d['rs_complete'][last]),
               reports=total, failed=failed, failed_percent=100 * failed / total if total else 0,
               above20=int(d['rs_above20'][last]), unknown=int(d['rs_unknown'][last]),
               pending=int(d['rs_complete'][last] - total - d['rs_unknown'][last]),
               partial_tx=int(d['rs_tx_partial'][last]), wire_errors=int(d['rs_wire_failed'][last]),
               app_pauses_ge20=len(pauses), max_app_pause_ms=round(max((ms for _, _, ms in pauses), default=0), 3),
               ordered_retry_ge20=len(retries),
               goodput_mbit=round(delta('app_rx_bytes') * 8e-6 / (stop - split), 3),
               parity_percent=round(100 * delta('rs_tx_parity') / max(1, delta('rs_tx_data')), 3),
               tx_cpu_percent=round(100 * delta('tx_cpu_ns') / (NS * (stop - split)), 2),
               rx_cpu_percent=round(100 * delta('rx_cpu_ns') / (NS * (stop - split)), 2))
    for r in range(16, 21):
        for col in ('reports', 'failed', 'needed'):
            row[f'{col}_r{r}'] = int(d[f'rs_{col}_r{r}'][last])
    if row['failed'] < sum(row[f'failed_r{r}'] for r in range(16, 21)) or row['pending'] < 0:
        raise ValueError(f'Несогласованные счётчики RS: {name}')
    if row['failed_r20'] != row['above20'] or row['reports_r20'] != row['above20'] + sum(row[f'needed_r{r}'] for r in range(16, 21)):
        raise ValueError(f'Несогласованные результаты проб R=20: {name}')
    return row


def figure(runs, summary):
    plt.rcParams.update({'font.size': 9.5, 'font.family': 'DejaVu Sans', 'axes.labelcolor': DARK,
                         'text.color': DARK, 'axes.spines.top': False, 'axes.spines.right': False})
    fig, axes = plt.subplots(4, len(runs), figsize=(5.0 * len(runs) + 1, 10.1), sharex='col', sharey='row', squeeze=False)
    fig.subplots_adjust(left=.095, right=.985, bottom=.125, top=.818, wspace=.135, hspace=.23)
    fig.suptitle('ETCP · замер RS по фактически принятым DATA и parity', x=.095, y=.976, ha='left', fontsize=20, weight='bold')
    fig.text(.095, .928, 'RTT 300 мс (150 + 150)  ·  окно 8 МиБ  ·  без шейпера  ·  потери включены на 00:20', fontsize=11, color=GRAY)
    legend = [Line2D([], [], color=BLUE), Line2D([], [], marker='.', color=GRAY, ls='none'),
              Line2D([], [], color=RED), Line2D([], [], color=ORANGE, ls='--'), Line2D([], [], color=GREEN),
              Line2D([], [], color=PURPLE, marker='x', ls='none', ms=4)]
    fig.legend(legend, ['Рабочий R при K=128', 'Пришли отчёты R=20', 'Не хватило символов', 'Из них не хватило R=20',
                        'RX после сборки · 1 с', 'Сборка ждала ретрансмит'],
               loc='upper left', bbox_to_anchor=(.092, .899), ncol=6, frameon=False, handlelength=1.8, columnspacing=1.15)
    all_stop = max(r[4] for r in runs)
    max_failed = max(1, max(row['failed'] for row in summary))
    max_rate = max(goodput_curve(d, t, stop)[1].max() for _, d, t, _, stop, _, _ in runs)
    max_pause = max(350, max(row['max_app_pause_ms'] for row in summary),
                    max((ms for *_, retries in runs for _, ms in retries), default=0))
    for col, (run, row) in enumerate(zip(runs, summary)):
        info, d, t, split, stop, pauses, retries = run
        a, b, c, e = axes[:, col]
        loss = f"{row['loss_forward_percent']:.2f}".replace('.', ',')
        a.set_title(f"{row['run']} · TX→RX {loss}%   |   отказы {row['failed']} / {row['reports']}", loc='left', fontsize=10.4, weight='bold', pad=11)
        for ax in (a, b, c, e):
            ax.axvspan(split, stop, color='#f4ddc8', alpha=.34, lw=0, zorder=-10)
            ax.axvline(split, color='#d28e61', lw=.8, zorder=-8)
            ax.set_xlim(0, all_stop)
            ax.grid(True, color='#dce6ee', lw=.6)
            ax.xaxis.set_major_locator(FixedLocator(np.arange(0, all_stop + .1, 5)))
            ax.xaxis.set_major_formatter(FuncFormatter(format_time))
        a.step(t, np.where(d['rs_k'] == 128, d['rs_r'].astype(float), np.nan), where='post', color=BLUE, lw=2)
        idx = np.flatnonzero(np.diff(d['rs_reports_r20'], prepend=0) > 0)
        a.scatter(t[idx], np.full(len(idx), 20.25), s=5, color=GRAY, alpha=.7, zorder=3)
        a.set_ylim(15.6, 20.57); a.set_yticks(range(16, 21))
        b.step(t, d['rs_failed'], where='post', color=RED, lw=1.65)
        b.step(t, d['rs_above20'], where='post', color=ORANGE, lw=1.4, ls='--')
        b.yaxis.set_major_locator(MaxNLocator(5, integer=True)); b.set_ylim(-.5, max_failed * 1.08)
        c.plot(*goodput_curve(d, t, stop), color=GREEN, lw=1.5)
        c.set_ylim(0, max_rate * 1.05); c.yaxis.set_major_locator(MaxNLocator(5))
        if pauses:
            start, end, ms = np.array(pauses).T
            e.hlines(ms, start, end, color=ORANGE, lw=1.15, alpha=.7)
            e.scatter(end, ms, color=ORANGE, s=12, lw=0)
        if retries:
            end, ms = np.array(retries).T
            e.scatter(end, ms, color=PURPLE, s=16, lw=.8, marker='x')
        e.set_yscale('log'); e.set_ylim(18, max_pause * 1.07)
        ticks = [tick for tick in (20, 50, 100, 200, 400, 800, 1200) if tick <= max_pause]
        e.set_yticks(ticks); e.set_yticklabels([str(tick) for tick in ticks]); e.minorticks_off()
        e.set_xlabel('Время от старта потока')
        e.text(.5, -.43, f"RX {row['goodput_mbit']:.1f} Мбит/с   ·   пауз ≥20 мс: {row['app_pauses_ge20']}",
               transform=e.transAxes, ha='center', color=GRAY, fontsize=9.6)
    for ax, label in zip(axes[:, 0], ('Проверочных\nсимволов, R', 'Отказы RS\nнакопительно', 'Скорость RX,\nМбит/с', 'Длительность\nпаузы, мс')):
        ax.set_ylabel(label)
    fig.text(.095, .019, 'Отказы отмечены по времени отчёта, оранжевые точки — конец паузы приложения. '
             'Блоки, чей отчёт ещё шёл на конце замера, не входят в долю отказов.', color=GRAY, fontsize=8.6)
    return fig


def required_figure(summary):
    fig, axes = plt.subplots(1, len(summary), figsize=(4.5 * len(summary) + .65, 4.7), sharey=True, squeeze=False)
    fig.subplots_adjust(left=.085, right=.985, bottom=.22, top=.69, wspace=.16)
    fig.suptitle('Сколько parity требовалось для восстановления', x=.085, y=.96, ha='left', fontsize=19, weight='bold')
    fig.text(.085, .862, 'Только фактически измеренные блоки 128/20. «>20» означает, что даже всех отправленных parity не хватило.',
             color=GRAY, fontsize=10)
    colors = [GREEN] + [BLUE] * 4 + [ORANGE]
    height = max(max(row[f'needed_r{r}'] for r in range(16, 21)) for row in summary)
    height = max(height, *(row['above20'] for row in summary))
    for ax, row in zip(axes[0], summary):
        counts = [row[f'needed_r{r}'] for r in range(16, 21)] + [row['above20']]
        ax.set_title(f"{row['run']} · 128/20: {row['reports_r20']} отчётов", loc='left', weight='bold', fontsize=10)
        ax.bar(np.arange(6), [v if v else np.nan for v in counts], width=.63, color=colors, zorder=3)
        ax.set_yscale('log'); ax.set_ylim(.69, max(10, height * 2.9))
        ax.grid(axis='y', color='#dce6ee', lw=.65); ax.minorticks_off()
        ax.set_xticks(np.arange(6), ('≤16', '17', '18', '19', '20', '>20'))
        ax.set_xlabel('Минимальный R')
        for i, count in enumerate(counts):
            ax.annotate(f'{count}', (i, max(count, 1)), xytext=(0, 4), textcoords='offset points', ha='center', color=DARK if count else GRAY)
    axes[0, 0].set_ylabel('Блоки, лог. шкала')
    fig.text(.085, .037, 'Гистограмма построена по измеренным блокам с R=20, включая контрольные и рабочие. '
             'Они не заменяют полный счётчик отказов всех профилей.', color=GRAY, fontsize=8.7)
    return fig


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    parser.add_argument('runs', nargs='+', type=Path)
    parser.add_argument('--labels', nargs='+')
    args = parser.parse_args()
    if args.labels and len(args.labels) != len(args.runs):
        parser.error('Число labels должно совпадать с числом прогонов')
    runs = [load(p) for p in args.runs]
    names = args.labels or [p.name for p in args.runs]
    summary = [summarize(name, run) for name, run in zip(names, runs)]
    args.output.mkdir(parents=True, exist_ok=True)
    with (args.output / 'summary.csv').open('w', newline='') as stream:
        writer = csv.DictWriter(stream, fieldnames=summary[0].keys())
        writer.writeheader(); writer.writerows(summary)
    timeline = figure(runs, summary)
    needed = required_figure(summary)
    timeline.savefig(args.output / 'rs-measured-timeline.png', dpi=160)
    needed.savefig(args.output / 'rs-measured-needed.png', dpi=160)
    with PdfPages(args.output / 'rs-measured-timeline.pdf') as pdf:
        pdf.savefig(timeline); pdf.savefig(needed)
    plt.close(timeline); plt.close(needed)


if __name__ == '__main__':
    main()
