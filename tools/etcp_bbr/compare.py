#!/usr/bin/env python3
"""Парное сравнение двух отчётов requirements.py с необязательным повтором исходной сборки."""
import argparse
import csv
import json
from collections import defaultdict
from pathlib import Path
from statistics import median

from requirements_report import INDEX, read_delivery, samples, write_csv

GROUP = ("case", "mode", "source", "load", "real", "full")
# Направление задаёт только цвет и счётчик улучшений по данной метрике.
METRICS = {
    "stable": ("Достигли 98%", 1),
    "stable_ms": ("Время до 98%, мс", -1),
    "bulk_kbps": ("Полезная скорость за 0,5–1 с разгона, кбит/с", 1),
    "t85_ms": ("Время до 85% полезной скорости от номинала, мс", -1),
    "line_t85_ms": ("Время до 85% загрузки линии, мс", -1),
    "app": ("Полезная скорость, кбит/с", 1),
    "wire_pct": ("Занято линии, п.п.", 1),
    "safe_error_pct": ("Ошибка базового темпа, п.п.", -1),
    "safe_over5_pct": ("Время выше полосы более чем на 5%, п.п.", -1),
    "safe_longest_ms": ("Самое долгое превышение более чем на 5%, мс", -1),
    "fall_over5_pct": ("Базовый темп выше 105% полосы на спаде, п.п.", -1),
    "fall_pace_over5_pct": ("Лимит отправки выше 105% полосы на спаде, п.п.", -1),
    "fall_peak_ms": ("Пик очереди на спаде, мс", -1),
    "fall_rtt_p95": ("P95 сглаженного RTT на спаде, мс", -1),
    "tail_util": ("Занято в конце, п.п.", 1),
    "wait_window_pct": ("Ожидание окна, п.п.", -1),
    "line_wait_ms": ("Средняя очередь, мс", -1),
    "early_peak_ms": ("Пик за первые 1,5 с разгона, мс", -1),
    "line_peak_ms": ("Пик очереди, мс", -1),
    "tail_wait_ms": ("Средняя в конце, мс", -1),
    "tail_peak_ms": ("Пик в конце, мс", -1),
    "rtt_p95": ("P95 сглаженного RTT, мс", -1),
    "ack_total": ("Подтверждения на обратном пути, кбит/с", -1),
    "ack": ("Отдельные ACK с Ethernet, кбит/с", -1),
    "ack_repeat": ("Из всех ACK на повтор списка, кбит/с", -1),
    "reverse_queue": ("Средняя очередь на обратном пути, мс", -1),
    "timeout": ("Потери по RTO, шт.", -1),
    "retries": ("Повторные DATA, шт.", -1),
    "retry_pct": ("Повторные отправки, п.п.", -1),
    "dropped": ("Сброшено из очереди, шт.", -1),
    "p95": ("P95 доставки, мс", -1),
    "video_recovered": ("Возврат к обычной задержке, 0 или 1", 1),
    "catchup_ms": ("Восстановление трансляции после сбоя, мс", -1),
    "peak_age_ms": ("Максимальный возраст кадра после начала сбоя, мс", -1),
    "frame_gap": ("Максимальная пауза между кадрами, мс", -1),
    "msg_gap": ("Максимальная пауза между сообщениями, мс", -1),
    "below_feed_ms": ("Лимит ниже 95% исходного расхода на линии, мс", -1),
    "pending_frames": ("Кадров к концу в очереди, шт.", -1),
}


def load_runs(folder):
    runs = {}
    with (folder/"runs.csv").open() as f:
        for row in csv.DictReader(f):
            key = tuple(row[k] for k in (*GROUP, "seed"))
            if row.get("error") or int(row["result"]):
                raise ValueError(f"{folder}/{row['id']} — ошибка стенда, сравнение остановлено")
            if key in runs:
                raise ValueError(f"{folder} — неоднозначная пара {key}")
            runs[key] = row
    if not runs:
        raise ValueError(f"{folder} — нет прогонов")
    return runs


def trace(path, video):
    """Общие с основным отчётом срезы, включая серии потерь ACK и кадры при заданной подаче."""
    with path.open() as f:
        first = next(r for r in csv.DictReader(f) if r["phase"] != "warmup")
    start = int(first["time_us"]) - int(first["dt_us"])
    frames, _, drops = read_delivery(path.with_name("delivery.csv"), 0, 0)
    points = []
    for p in samples(path, frames, [], drops, video, start):
        row = [round(p[0]/1000, 3), round(p[INDEX["wire"]]*8/p[1], 3), p[INDEX["peak_ms"]],
               p[INDEX["rtt"]], p[INDEX["pace"]]/1000, p[INDEX["capacity"]]/1000, p[INDEX["window"]]/1000]
        if video:
            row.extend((p[INDEX["age"]], p[INDEX["backlog"]]))
        # Отдельный ACK уже включает повторный список. В DATA и служебных датаграммах учитываем только добавку.
        ack = None
        if p[INDEX["ack_piggy"]] is not None:
            ack = round(sum(p[INDEX[k]] for k in ("ack", "ack_piggy", "ack_other"))*8000/p[1], 3)
        row.extend((p[INDEX["reverse"]], ack, p[INDEX["retries"]], p[INDEX["backloss"]]))
        points.append(row)
    return points


def differences(rows, metric):
    """Все величины для одной пары, включая пропущенное время достижения порога."""
    values = [float(r[metric]) if r.get(metric) else None for r in rows]
    a, b = values[:2]
    control = values[2] if len(rows) == 3 else None
    return dict(base=a, test=b, repeat=control,
                delta=round(b-a, 6) if a is not None and b is not None else None,
                noise=round(abs(control-a), 6) if a is not None and control is not None else None)


def aggregate(metric, pairs):
    """Разности внутри пар. Для бинарного результата и сбросов считаем суммарное изменение."""
    total = metric in ("stable", "dropped")
    direction = METRICS[metric][1]
    both = [p for p in pairs if p["delta"] is not None]
    noise = [p["noise"] for p in pairs if p["noise"] is not None]
    controls = [p for p in both if p["repeat"] is not None]

    def value(key):
        if not both:
            return None
        values = [p[key] for p in both]
        return round(sum(values) if total else median(values), 6)

    return dict(metric=metric, n=len(both), runs=len(pairs), base=value("base"), test=value("test"), delta=value("delta"),
                better=sum(p["delta"]*direction > 0 for p in both), worse=sum(p["delta"]*direction < 0 for p in both),
                low=min((p["delta"] for p in both), default=None), high=max((p["delta"] for p in both), default=None),
                noise_n=len(noise), noise=round(median(noise), 6) if noise else None,
                control=value("repeat") if controls and len(controls)==len(both) else None,
                better_both=sum(p["delta"]*direction > 0 and (p["test"]-p["repeat"])*direction > 0 for p in controls),
                worse_both=sum(p["delta"]*direction < 0 and (p["test"]-p["repeat"])*direction < 0 for p in controls),
                control_n=len(controls))


def compare(folders):
    series = [load_runs(folder) for folder in folders]
    groups = defaultdict(list)
    for folder, runs in zip(folders[1:], series[1:]):
        if runs.keys() != series[0].keys():
            mismatch = sorted(runs.keys() ^ series[0].keys())[0]
            raise ValueError(f"{folder} — различается набор прогонов, первая непарная запись {mismatch}")
    for key in sorted(series[0], key=lambda k: (*k[:-1], int(k[-1]))):
        rows = [runs[key] for runs in series]
        if len(rows) == 3 and any(rows[0].get(k) != rows[2].get(k) for k in ("controller", "model")):
            raise ValueError(f"{key} — в повторе другой регулятор или модель")
        paths = [folder/r["id"] for folder, r in zip(folders, rows)]
        if len({(p/"plan.txt").read_bytes() for p in paths}) != 1:
            raise ValueError(f"{key} — различаются планы эмулятора")
        if len({r["affinity"] for r in rows}) != 1:
            raise ValueError(f"{key} — разные CPU {', '.join(r['affinity'] for r in rows)}")
        groups[key[:-1]].append((rows, paths))

    totals, pairs, charts = [], [], []
    for key, group in groups.items():
        fields = dict(zip(GROUP, key))
        first = group[0][0][0]
        table = []
        for metric in METRICS:
            if metric == "pending_frames" and fields["source"] == "0":
                continue
            if not any(r.get(metric) for rows, _ in group for r in rows):
                continue
            values = [differences(rows, metric) for rows, _ in group]
            for (rows, _), v in zip(group, values):
                pairs.append(dict(**fields, seed=rows[0]["seed"], metric=metric, **v))
            row = aggregate(metric, values)
            totals.append(dict(**fields, **row))
            table.append(row)
        video = int(fields["source"]) > 0
        curves = [dict(seed=rows[0]["seed"], lines=[trace(path/"data.csv", video) for path in paths]) for rows, paths in group]
        charts.append(dict(**fields, title=first["title"], table=table, curves=curves))
    return totals, pairs, charts


def build(folders, out):
    totals, pairs, charts = compare(folders)
    out.mkdir(parents=True, exist_ok=True)
    write_csv(out/"deltas.csv", totals)
    write_csv(out/"pairs.csv", pairs)
    data = json.dumps(dict(groups=charts, metrics=METRICS, names=[p.name for p in folders]),
                      ensure_ascii=False, separators=(",", ":"), allow_nan=False).replace("<", "\\u003c")
    html = Path(__file__).with_suffix(".html").read_text()
    (out/"comparison.html").write_text(html.replace("__DATA__", data))
    count = sum(len(c["curves"]) for c in charts)
    print(f"{out}/comparison.html — {count} пар, {len(charts)} групп, серий {len(folders)}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base", type=Path)
    parser.add_argument("test", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--repeat", type=Path, help="Повтор исходной сборки для оценки разброса")
    args = parser.parse_args()
    build([args.base, args.test] + ([args.repeat] if args.repeat else []), args.out)
