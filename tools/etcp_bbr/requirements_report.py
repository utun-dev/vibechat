#!/usr/bin/env python3
"""Из каталога опытов requirements.py построить автономный HTML, CSV прогонов и фаз."""
import argparse
import base64
from bisect import bisect_left
import csv
from collections import defaultdict
from concurrent.futures import ProcessPoolExecutor
from itertools import groupby
import json
from pathlib import Path
import re
from statistics import median
import zlib

from requirements import PHASES

# Храним реальные интервалы в мкс, объём в байтах, заданные скорости в кбит/с, задержки в мс.
WARMUP_US = 3000000  # WARMUP_MS в test_etcp_multipath, граница расписания кадров.
FIELDS = ("us dt capacity app wire pace rtt rtt2 forward reverse back ack retries lost dropped parity "
          "repairs failed age backlog flight window rx1 rx2 phase backloss attempts gaploss timeout window_blocks pacing_blocks "
          "data parity_packets rx_packets reverse_packets q_us bq_us rtt_min receiver backdrop queued ingress "
          "ack_packets ack_entries ack_delay_us ethernet retry_line wait_window wait_pacer wait_io wait_limit "
          "mtx mrx error safe pauses resumes starts wait_us peak_us wait_ms peak_ms brake checks matches peak_rtt data_min_line data_max_line short_data jitter jitter2 "
          "ack_piggy ack_other ack_repeat ack_repeat_piggy ack_retired acked stalled recovering").split()
INDEX = {key:i for i,key in enumerate(FIELDS)}


def percentile(values, percent):
    if not values:
        return None
    return sorted(values)[(len(values)*percent+99)//100-1]


def ratio(a, b):
    return round(a/b, 3) if b else 0


def read_delivery(path, start, end):
    frames, reports, drops = [], [], []
    with path.open() as f:
        for record in csv.DictReader(f):
            t, u = int(record["start_us"]), int(record["end_us"])
            if record["kind"] == "frame":
                frames.append((t,u))
            elif record["kind"] in ("drop", "ack_drop"):
                drops.append((t, record["kind"] == "ack_drop"))
            elif record["kind"] == "rs" and start < t <= end:
                n = int(record["failed"])
                if n:
                    if n > int(record["k"]):
                        raise ValueError(f"{path} — число потерь больше K")
                reports.append((t,int(record["path"]),n))
    if any(t >= v or u > w for (t,u),(v,w) in zip(frames, frames[1:])):
        raise ValueError(f"{path} — нарушен порядок кадров")
    return frames, sorted(reports), drops


def samples(path, frames, reports, drops, source, start):
    """Суммировать пути, учитывая общую доставку приложения один раз на соединение."""
    with path.open() as f:
        reader = csv.reader(f)
        names = {key:i for i,key in enumerate(next(reader))}
        frame_i = report_i = drop_i = 0
        prev = start
        fields = ("configured_kbps app_delta_bytes wire_sent_bytes pacing_Bps srtt_us channel_queue_sum_us channel_sent_packets "
                  "ack_only_wire_bytes retries channel_lost channel_dropped parity_line_bytes rs_repairs flight_bytes cwnd_bytes "
                  "data_packets loss_gap loss_rto selector_window selector_pacing data_tx_bytes rs_r min_rtt_us recv_bytes "
                  "channel_pending channel_received_bytes ack_only_packets ack_only_entries ack_only_delay_sum_us "
                  "retry_line_bytes wait_window_us wait_pacer_us wait_io_us wait_limit_us measured_tx_Bps measured_rx_Bps "
                  "error_Bps safe_Bps rs_pauses rs_resumes").split()
        if "parity_line_bytes" not in names:
            raise ValueError(f"{path} — старый формат без учёта Ethernet, требуется новый замер")
        has_wait = "line_starts" in names
        if has_wait:
            fields += ["line_starts", "line_wait_us", "line_peak_us"]
        has_model = "brake_pm" in names
        if has_model:
            fields += ["brake_pm","predictions","matches","rtt_max_us"]
        jitter_index = len(fields)
        fields.append("jitter_us")
        sizes_index = len(fields)
        has_sizes = "data_min_line" in names
        if has_sizes:
            fields += ["data_min_line","data_max_line","short_data"]
        ack_index = len(fields)
        has_ack_cost = "ack_repeat_bytes" in names
        if has_ack_cost:
            fields += ["ack_piggy_bytes","ack_other_bytes","ack_repeat_bytes","ack_repeat_piggy_bytes","ack_repeat_retired"]
        recovery_index = len(fields)
        if "recovering" in names:
            fields += ["acked_bytes", "stalled", "recovering"]
        cols = [names[k] for k in fields]
        for ts, rows in groupby(reader, lambda row: row[names["time_us"]]):
            tx, rx = {}, {}
            interval = label = None
            for row in rows:
                phase = row[names["phase"]]
                if phase in ("warmup","drain"):
                    continue
                dt = int(row[names["dt_us"]])
                side = tx if row[names["side"]] == "0" else rx
                link = int(row[names["path"]])
                if link in side or interval is not None and (dt != interval or phase != label):
                    raise ValueError(f"{path} — несогласованный срез t={ts}")
                interval, label = dt, phase
                side[link] = [int(row[i]) for i in cols]
            if not tx and not rx:
                continue
            t = int(ts)
            if set(tx) != set(rx) or dt <= 0 or t-prev != dt or 0 not in tx:
                raise ValueError(f"{path} — неполный срез t={t} dt={dt} prev={prev}")
            prev = t
            a = tx[0]
            b = tx.get(1)
            x = [sum(v) for v in zip(*tx.values())] if b else a
            y = [sum(v) for v in zip(*rx.values())] if b else rx[0]
            age = None
            while frame_i < len(frames) and frames[frame_i][1] <= t:
                due, arrived = frames[frame_i]
                if due >= WARMUP_US:
                    age = max(age or 0, round((arrived-due)/1000, 1))
                frame_i += 1
            bad = 0
            while report_i < len(reports) and reports[report_i][0] <= t:
                bad += reports[report_i][2]
                report_i += 1
            forward_drops = reverse_drops = 0
            while drop_i < len(drops) and drops[drop_i][0] <= t:
                if drops[drop_i][1]:
                    reverse_drops += 1
                else:
                    forward_drops += 1
                drop_i += 1
            backlog = max(0, ((t+1)*30-1)//1000000-frame_i) if source else 0
            # Число и сумма относятся к начатым кадрам, пик берём по одному пакету на любом из путей.
            peak = max(row[42] for row in tx.values()) if has_wait else None
            wait = [x[40], x[41], peak, ratio(x[41], 1000*x[40]) if x[40] else None, peak/1000] if has_wait else [None]*5
            model = [max(row[43] for row in tx.values())/10, x[44], x[45],
                     max(row[46] for row in tx.values())/1000] if has_model else [None]*4
            sizes = [min((row[sizes_index] for row in tx.values() if row[sizes_index]), default=0),
                     max(row[sizes_index+1] for row in tx.values()), x[sizes_index+2]] if has_sizes else [None]*3
            # Стоимость снята на TX подтверждений, результат применения — на противоположном конце.
            feedback = [*y[ack_index:ack_index+4], x[ack_index+4]] if has_ack_cost else [None]*5
            yield [t-start, dt, x[0], a[1], x[2], round(x[3]*.008), round(a[4]/1000,2),
                   round(b[4]/1000,2) if b else None, ratio(x[5],1000*x[6]), ratio(y[5],1000*y[6]), y[2], y[7], x[8],
                   x[9]+forward_drops, x[10], x[11], y[12], bad, age, backlog, x[13], x[14], a[2], b[2] if b else 0,
                   phase, y[9]+reverse_drops, x[15], x[16], x[17], x[18], x[19], x[20], x[21], x[6], y[6], x[5], y[5], a[22], y[23], y[10], x[24], x[25],
                   y[26], y[27], y[28], x[2]-20*x[6], x[29], *(ratio(n,len(tx)) for n in x[30:34]),
                   *(round(n*.008,2) for n in x[34:38]), x[38], x[39], *wait, *model, *sizes,
                   a[jitter_index]/1000, b[jitter_index]/1000 if b else None, *feedback,
                   *(x[recovery_index:] or [None]*3)]


def sustained(points, target):
    """Начало и конец первых двух соседних секунд, в каждой занято не менее 98% линии."""
    times, volume = [0], [0]
    for p in points:
        times.append(times[-1]+p[INDEX["dt"]])
        volume.append(volume[-1]+p[INDEX["wire"]])
    def enough(a, b):
        return (volume[b]-volume[a])*800000 >= 98*target*(times[b]-times[a])
    for i, t in enumerate(times):
        j = bisect_left(times, t+1000000)
        if j == len(times):
            break
        k = bisect_left(times, times[j]+1000000)
        if k == len(times):
            break
        if enough(i, j) and enough(j, k):
            return t/1000, times[k]/1000
    return None, None


def ramp(points, events, start):
    """Скорость последние 5 с и первое полное окно от 250 мс с полезной скоростью ≥ 85% полосы."""
    dt, app, window = INDEX["dt"], INDEX["app"], INDEX["window_blocks"]
    begin = points[0][0]-points[0][dt]
    target = points[0][INDEX["capacity"]]
    left = elapsed = delivered = blocked = line = 0
    crossing = line_crossing = None
    for p in points:
        elapsed += p[dt]
        delivered += p[app]
        line += p[INDEX["wire"]]
        if crossing is None and p[window]:
            blocked += p[dt]
        while elapsed-points[left][dt] >= 250000:
            elapsed -= points[left][dt]
            delivered -= points[left][app]
            line -= points[left][INDEX["wire"]]
            left += 1
        if elapsed >= 250000:
            if line_crossing is None and line*800000 >= 85*target*elapsed:
                line_crossing = (p[0]-begin)/1000
            if crossing is None and delivered*800000 >= 85*target*elapsed:
                crossing = (p[0]-begin)/1000
            if crossing is not None and line_crossing is not None:
                break
    tail = [p for p in points if p[0] > points[-1][0]-5000000]
    with events.open() as f:
        waits = [e for e in csv.DictReader(f) if e["side"] == "0" and e["reason"] == "no-forward-rate"
                 and begin < int(e["time_us"])-start <= points[-1][0]]
    first, confirmed = sustained(points, target)
    # Одинаковая длина наблюдения при любом исходе T98. Включаем срез, пересекающий правую границу.
    early = [p for p in points if p[0]-p[dt] < begin+1500000 and p[INDEX["starts"]]]
    # Как в periodic-distant. Берём срезы с серединой в окне 0,5–1 с, делим на их фактическую длительность.
    bulk = []
    if points[-1][0]-begin >= 1000000:
        bulk = [p for p in points if 500000 <= p[0]-begin-p[dt]/2 < 1000000]
    tail_starts = sum(p[INDEX["starts"]] or 0 for p in tail)
    settled = [p for p in points if confirmed is not None and p[0]-p[dt]-begin >= confirmed*1000]
    return dict(stable_ms=first, confirmed_ms=confirmed, stable=int(first is not None),
                bulk_kbps=ratio(8000*sum(p[app] for p in bulk), sum(p[dt] for p in bulk)) if bulk else None,
                early_peak_ms=max((p[INDEX["peak_ms"]] for p in early), default=None),
                tail_util=ratio(sum(p[INDEX["wire"]] for p in tail)*800000, target*sum(p[dt] for p in tail)),
                tail_wait_ms=ratio(sum(p[INDEX["wait_us"]] for p in tail),1000*tail_starts) if tail_starts else None,
                tail_peak_ms=max(p[INDEX["peak_ms"]] for p in tail) if tail_starts else None,
                tail_rtt_p95=percentile([p[INDEX["rtt"]] for p in tail],95),
                settled_peak_ms=max((p[INDEX["peak_ms"]] for p in settled if p[INDEX["peak_ms"]] is not None),default=None),
                settled_rtt_max=max((p[INDEX["peak_rtt"]] for p in settled if p[INDEX["peak_rtt"]]),default=None),
                settled_drops=sum(p[INDEX["dropped"]] for p in settled) if settled else None,
                settled_wait_ms=ratio(sum(p[INDEX["wait_us"]] or 0 for p in settled),
                                      1000*sum(p[INDEX["starts"]] or 0 for p in settled)) if settled and tail_starts else None,
                ramp_drops=sum(p[INDEX["dropped"]] for p in points), t85_ms=crossing, line_t85_ms=line_crossing, reached=int(crossing is not None), target=target,
                tail_kbps=ratio(sum(p[app] for p in tail)*8000,sum(p[dt] for p in tail)),
                window_slices_ms=blocked/1000, no_rate=len(waits), no_baseline=sum(e["forward_rate_reason"]=="no-rx-baseline" for e in waits))


def summary(points, frames, reports, source, start, frame_lo, frame_hi, stop=None):
    def total(key):
        col = INDEX[key]
        return sum(p[col] for p in points)

    def series(key):
        return [p[INDEX[key]] for p in points]

    duration = total("dt")
    lo = start+points[0][0]-points[0][1]
    hi = start+points[-1][0]
    # Кадры задаёт план подачи [начало, конец). Последний poll может выйти за границу на долю мс.
    selected = [(t,u) for t,u in frames if frame_lo <= t < frame_hi]
    ages = [round((u-t)/1000,2) for t,u in selected]
    boundary = hi if stop is None else stop
    on_stop = sum(u <= boundary for _,u in selected)
    data_min = min((n for n in series("data_min_line") if n), default=None)
    starts = total("starts") if points[0][INDEX["starts"]] is not None else 0
    count = ((frame_hi*30-1)//1000000 - (frame_lo*30-1)//1000000) if source else 0
    times = [lo] + [u for _,u in frames if lo < u <= hi] + [hi]
    gap = max(b-a for a,b in zip(times,times[1:]))/1000 if source else None
    rate = lambda key: ratio(8000*total(key), duration)
    ack_cost = {}
    if points[0][INDEX["ack_piggy"]] is not None:
        # Полный кадр только у отдельного ACK. ACK_REPEAT уже включён в один из трёх видов расхода.
        ack_cost = {k:rate(k) for k in ("ack_piggy","ack_other","ack_repeat","ack_repeat_piggy")}
        ack_cost["ack_total"] = ratio(8000*(total("ack")+total("ack_piggy")+total("ack_other")), duration)
        ack_cost["ack_retired"] = total("ack_retired")
    cap = ratio(sum(p[2]*p[1] for p in points),duration)
    tail = [p for p in points if p[0] > points[-1][0]-5000000]
    def tail_rate(key):
        return ratio(sum(p[INDEX[key]] for p in tail)*8000, sum(p[1] for p in tail))
    def wait_pct(key):
        return ratio(100*total(key), duration)
    # Один порог на физический путь. Нельзя складывать по одной потере с двух линков.
    failures = defaultdict(list)
    last = {}
    for t, path, n in reports:
        if lo < t <= hi:
            failures[path].extend([t]*n)
            last[path] = t
    pairs = [(p,t) for p,ts in failures.items() for a,t in zip(ts,ts[1:]) if t-a < 1000000]
    later = any(last[p] > t + 1000000 for p,t in pairs)
    return dict(duration_s=round(duration/1e6,3), samples=len(points), max_dt=round(max(series("dt"))/1000,3),
                late=sum(d>37500 for d in series("dt")), capacity=cap, app=rate("app"), wire=rate("wire"),
                ethernet=rate("ethernet"), retry_line=rate("retry_line"), ingress=rate("ingress"),
                # Пропорция за интервал, включая повторы и служебные пакеты. Не прогноз пропускной способности.
                source_line=ratio(source*total("wire"),total("app")) if source and total("app") else None,
                tail_app=tail_rate("app"), tail_line=tail_rate("wire"), tail_backlog_delta=tail[-1][INDEX["backlog"]]-tail[0][INDEX["backlog"]],
                wait_window_pct=wait_pct("wait_window"), wait_pacer_pct=wait_pct("wait_pacer"),
                wait_io_pct=wait_pct("wait_io"), wait_limit_pct=wait_pct("wait_limit"),
                rs_pauses=total("pauses"), rs_resumes=total("resumes"),
                app_pct=ratio(100*rate("app"),source or cap), wire_pct=ratio(100*rate("wire"),cap),
                reverse=rate("back"), ack=rate("ack"), parity=rate("parity"), repairs=total("repairs"),
                ack_group=ratio(total("ack_entries"), total("ack_packets")), ack_bytes=ratio(total("ack"), total("ack_entries")),
                ack_hold_ms=ratio(total("ack_delay_us"), 1000*total("ack_entries")),
                failed_data=sum(map(len,failures.values())), exceed=int(bool(pairs)), later=int(later), frames=count, finished=len(ages),
                finished_at_stop=on_stop, finished_after=len(ages)-on_stop, pending_frames=count-on_stop,
                data_min_line=data_min, data_max_line=max(series("data_max_line")) if data_min else None,
                short_pct=ratio(100*total("short_data"),total("attempts")) if data_min else None,
                line_wait_ms=ratio(total("wait_us"),1000*starts) if starts else None,
                line_peak_ms=max(series("peak_ms")) if starts else None,
                brake_max=max(series("brake")) if points[0][INDEX["brake"]] is not None else None,
                predictions=total("checks") if points[0][INDEX["checks"]] is not None else None,
                matches=total("matches") if points[0][INDEX["matches"]] is not None else None,
                missing=count-len(ages), p95=percentile(ages,95), p99=percentile(ages,99), frame_gap=gap,
                backlog=max(series("backlog")), end_backlog=points[-1][INDEX["backlog"]],
                rtt_p50=median(series("rtt")), rtt_p95=percentile(series("rtt"),95), rtt2_p50=median(series("rtt2")) if points[0][7] is not None else None,
                queue=ratio(total("q_us"),1000*total("rx_packets")), reverse_queue=ratio(total("bq_us"),1000*total("reverse_packets")),
                retries=total("retries"), retry_pct=ratio(100*total("retries"),total("attempts")),
                lost=total("lost"), back_lost=total("backloss"), dropped=total("dropped"), back_dropped=total("backdrop"),
                gaploss=total("gaploss"), timeout=total("timeout"), window_blocks=total("window_blocks"),
                pacing_blocks=total("pacing_blocks"), cwnd=median(series("window")), flight=median(series("flight")),
                srtt_under_8_ms=sum(p[1] for p in points if 0 < p[6] < 8)/1000,
                path1=rate("rx1"), path2=rate("rx2"), **ack_cost)


def encode(points):
    # Полные ряды по столбцам сжимаются лучше. Ни один промежуточный отсчёт не выбрасывается.
    rows = {name:[p[i] for p in points] for i,name in enumerate(FIELDS) if name not in
            ("peak_us","attempts","short_data","data","parity_packets","rx_packets","reverse_packets","q_us","bq_us","rtt_min")}
    return base64.b64encode(zlib.compress(json.dumps(rows,separators=(',',':')).encode(), 3)).decode()


def adaptive_events(rows):
    """Проверить переходы для каждого пути. Последний шаг может прерваться с окончанием записи."""
    state = {}
    recovering = {}
    allowed = {"CRUISE": ("CRUISE_PROBE", "DRAIN"), "CRUISE_PROBE": ("CRUISE", "DRAIN"), "DRAIN": ("CRUISE",)}
    probes = accepted = expired = drains = 0
    for row in rows:
        if row["kind"] == "path" and row["reason"] == "reset":
            path = (row["side"], row["path"])
            recovering.pop(path, None)
            state.pop(path, None)
            continue
        if row["kind"] == "recovery":
            path = (row["side"], row["path"])
            reason = row["reason"]
            if reason == "no-progress":
                recovering[path] = (int(row["cwnd_after"]), None)
            elif reason in ("first-response", "till-probe"):
                mss, first = recovering.get(path, (0, None))
                if (not mss or first or int(row["cwnd_before"]) != mss or
                        not mss <= int(row["cwnd_after"]) <= 4*mss):
                    raise ValueError(f"Недопустимое окно на первом ответе пути {path}, t={row['time_us']}")
                recovering[path] = (mss, reason)
            elif reason == "rtt-confirmed":
                mss, first = recovering.pop(path, (0, None))
                if (first != "till-probe" or not 0 < int(row["rtt_us"]) < 2**32-1 or int(row["acked_bytes"]) <= 0 or
                        not 3*mss == int(row["threshold"]) <= int(row["value"])):
                    raise ValueError(f"Восстановление без подтверждённого RTT на пути {path}, t={row['time_us']}")
            elif reason == "delivery-confirmed":
                if not recovering.pop(path, None) or not int(row["fresh_feedback"]) or not int(row["acked_bytes"]):
                    raise ValueError(f"Восстановление без свежей доставки на пути {path}, t={row['time_us']}")
            continue
        if row["kind"] != "bbr":
            continue
        path = (row["side"], row["path"])
        before, after = row["from"], row["to"]
        if state.get(path, "CRUISE") != before or after not in allowed.get(before, ()):
            raise ValueError(f"Недопустимый переход {before} → {after} на пути {path}, t={row['time_us']}")
        state[path] = after
        if after == "CRUISE_PROBE":
            if path in recovering:
                raise ValueError(f"Рост до подтверждения доставки на пути {path}, t={row['time_us']}")
            if row["reason"] == "window-probe":
                if int(row["step_Bps"]) != int(row["safe_Bps"]) or int(row["cwnd_after"]) <= int(row["cwnd_before"]):
                    raise ValueError(f"Некорректная проба окна на пути {path}")
            elif int(row["step_Bps"]) <= int(row["safe_Bps"]):
                raise ValueError(f"Проба без прибавки на пути {path}, t={row['time_us']}")
            probes += 1
        drains += after == "DRAIN"
        accepted += row["reason"] in ("probe-accepted", "window-accepted")
        expired += before == "CRUISE_PROBE" and row["reason"] == "feedback-timeout"
    return dict(probes=probes, accepted=accepted, expired=expired, drains=drains)


def thaw_summary(log):
    """Замеряем продвижение ACK_TILL на отправителе до закрытия старой серии, включая поздние ответы."""
    m = re.search(r"Network thaw pending=(\d+) originals=(\d+) advances=(\d+) first_us=(\d+) gap_us=(\d+) cleared_us=(\d+) retries=(\d+)", log)
    if not m:
        return {}
    pending, originals, advances, first, gap, cleared, retries = map(int, m.groups())
    if originals > pending or advances > pending or bool(pending) != bool(advances) or first + gap > cleared:
        raise ValueError(f"Несогласованный прогресс ACK_TILL после паузы — {m.group()}")
    return dict(thaw_pending=pending, thaw_originals=originals, thaw_advances=advances, thaw_first_ms=first/1000,
                thaw_gap_ms=gap/1000, thaw_clear_ms=cleared/1000, thaw_retries=retries)


def adaptive_rounds(rows, start, end):
    """Решения по пробам отправителя. Одна непрерывная проба может дать несколько замеров."""
    rounds = paired = limits = partial = 0
    window_drops = 0
    first_drop = {}
    pending = {}
    late = confirmed = 0
    for r in rows:
        if r["side"] != "0" or not start < int(r["time_us"]) <= end:
            continue
        # Открытие видно при торможении, результат — на следующих решениях того же пути.
        # Сохранённый предел может пережить несколько измерений. Считаем каждый интервал один раз.
        if int(r.get("tail_first", 0)):
            path = r["path"]
            if int(r["tail_through"]):
                pending[path] = r["tail_first"]
            elif pending.pop(path, None) == r["tail_first"]:
                late += 1
                if int(r["tail_confirmed"]):
                    if not int(r["tail_paired_bytes"]) or int(r["tail_tx_Bps"]) <= int(r["tail_rx_Bps"]):
                        raise ValueError(f'Предел после торможения без отставания парного RX в момент {r["time_us"]} мкс')
                    confirmed += 1
        # При закрытом окне средние TX и RX могут упасть вместе. Разные объёмы требуют разбора на уровне DATA.
        if r["phase"] == "CRUISE" and r.get("action") == "forward-queue":
            tx, rx, wait = (int(r[k]) for k in ("tx_us", "rx_us", "window_us"))
            before, after = int(r["base_Bps"]), int(r["safe_Bps"])
            if (0 < rx <= tx < 2*wait and 3*after < 2*before and int(r["trend"]) and int(r["forward_us"]) <= 0
                    and int(r["tx_bytes"]) > int(r["rx_bytes"])):
                window_drops += 1
                if not first_drop:
                    first_drop = dict(window_drop_ms=(int(r["time_us"])-start)/1000, window_drop_path=int(r["path"]),
                                      window_drop_tx=int(r["tx_bytes"]), window_drop_rx=int(r["rx_bytes"]),
                                      window_drop_wait_ms=wait/1000, window_drop_span_ms=tx/1000,
                                      window_drop_from_kbps=before/125, window_drop_to_kbps=after/125)
        if r["phase"] != "CRUISE_PROBE":
            continue
        volume = int(r["paired_bytes"])
        if volume and not volume == int(r["tx_bytes"]) == int(r["rx_bytes"]):
            raise ValueError(f'Несогласованные объёмы TX/RX в момент {r["time_us"]} мкс')
        if r["fit"] != "unknown" and not (volume and int(r["hypothesis_Bps"]) and int(r["tx_us"])):
            raise ValueError(f'Прогноз без парного замера или гипотезы в момент {r["time_us"]} мкс')
        rounds += 1
        paired += bool(volume)
        if r["limit_before"] == "0" and r["limit_after"] == "1":
            limits += 1
            previous = max(int(r["base_Bps"]), int(r["prior_rx_Bps"]))
            partial += r["action"] == "flat-bw" and int(r["rx_Bps"]) > previous + int(r["error_Bps"])
    return dict(probe_rounds=rounds, paired_rounds=paired, new_limits=limits, limits_after_gain=partial,
                late_windows=late, late_confirmed=confirmed, window_drops=window_drops, **first_drop)


def tracking(points):
    """Сравниваем опору BBR и темп с полосой на каждом срезе. Проба временно меняет только темп."""
    dt, cap, safe, pace = (INDEX[k] for k in ("dt", "capacity", "safe", "pace"))
    duration = sum(p[dt] for p in points)
    error = over = pace_over = streak = longest = 0
    for p in points:
        if p[cap] <= 0:
            raise ValueError(f'Нет положительной полосы шейпера на отметке {p[0]} мкс')
        error += abs(p[safe]-p[cap]) / p[cap] * p[dt]
        if 100*p[pace] > 105*p[cap]:
            pace_over += p[dt]
        streak = streak + p[dt] if 100*p[safe] > 105*p[cap] else 0
        longest = max(longest, streak)
        if streak:
            over += p[dt]
    return dict(safe_kbps=ratio(sum(p[safe]*p[dt] for p in points), duration),
                pace_kbps=ratio(sum(p[pace]*p[dt] for p in points), duration),
                safe_error_pct=ratio(100*error, duration), safe_over5_pct=ratio(100*over, duration),
                pace_over5_pct=ratio(100*pace_over, duration), safe_longest_ms=longest/1000)


def glitch_recovery(points, reference):
    """Начало последнего устойчивого участка. Проверяем каждое скользящее окно вплоть до следующего сбоя."""
    dt, app, acked, safe, wire, rtt, stalled, recovering = (
        INDEX[k] for k in ("dt", "app", "acked", "safe", "wire", "rtt", "stalled", "recovering"))
    if points[0][recovering] is None:
        raise ValueError("Для глюкодрома нужен стенд со счётчиком восстановления UDP")
    begin = points[0][0] - points[0][dt]
    capacity = points[0][INDEX["capacity"]]
    # Идём от конца, чтобы короткий выход на прежнюю скорость перед новым провалом не считался успехом.
    end = len(points)
    elapsed = volume = confirmed = sent = model = high_rtt_us = 0
    ready = peak = None
    max_rtt = 0
    reason = "недостаточно наблюдений"
    for i in reversed(range(len(points))):
        p = points[i]
        if p[stalled] or p[recovering]:
            reason = "путь ещё восстанавливается"
            break
        if not 0 < p[rtt] <= 80:
            reason = "RTT"
            break
        # Проба полосы может поднять RTT выше 60 мс максимум на один исходный RTT за секунду.
        max_rtt = max(max_rtt, p[rtt])
        if p[rtt] > 60:
            high_rtt_us += p[dt]
        elapsed += p[dt]
        volume += p[app]
        confirmed += p[acked]
        sent += p[wire]
        model += p[safe]*p[dt]
        while elapsed - points[end-1][dt] >= 1000000:
            end -= 1
            old = points[end]
            elapsed -= old[dt]
            volume -= old[app]
            confirmed -= old[acked]
            sent -= old[wire]
            model -= old[safe]*old[dt]
            if old[rtt] > 60:
                high_rtt_us -= old[dt]
        if high_rtt_us > 40000:
            reason = "RTT"
            break
        if elapsed < 1000000:
            continue
        if min(volume, confirmed)*8000 < .90*reference*elapsed:
            reason = "доставка или ACK"
            break
        if sent*8000 < .90*capacity*elapsed or not .9*capacity*elapsed <= model <= 1.1*capacity*elapsed:
            reason = "темп BBR или загрузка линии"
            break
        start = p[0] - p[dt]
        if points[-1][0] - start >= 2000000:
            ready = (start - begin)/1000
            peak = max_rtt
    return dict(recovery_ms=ready, last_limit=reason if ready != 0 else "", recovered_rtt_peak_ms=peak)


def video_recovery(points, frames, phases, start):
    """Время до возврата в обычный возраст кадров после каждого сбоя. Хвост дренажа не считается."""
    first = start + phases[0]["end"]
    ages = [u-t for t,u in frames if first-2000000 < u <= first]
    normal = percentile(ages, 95)
    stable = 59 <= len(ages) <= 61
    if not normal:
        raise ValueError("Нет видео перед сбоем")
    deadline = normal + 33334  # Разрешаем отставание ещё на один кадр при 30 кадрах/с.
    # Защита от ложного успеха при уже растущей очереди. Сравниваем с началом того же окна.
    stable &= max(ages[-15:]) <= percentile(ages[:30], 95) + 33334
    base = [p for p in points if first-2000000 < start+p[0] <= first]
    line = ratio(8000*sum(p[INDEX["wire"]] for p in base), sum(p[1] for p in base))
    tests = []
    for fault, after in zip(phases, phases[1:]):
        if fault["phase"] != "changed":
            continue
        if after["phase"] != "restored":
            raise ValueError("После сбоя нет фазы восстановления")
        begin, resume, stop = (start+v for v in (fault["begin"], fault["end"], after["end"]))
        # Учитываем и кадры, уже летевшие в момент сбоя. Проверяем последнюю просрочку,
        # чтобы первая пачка доставленных кадров не скрыла повторную остановку.
        arrivals = [(u, u-t) for t,u in frames if begin < u <= stop]
        last = max((u for u,age in arrivals if age > deadline), default=resume)
        cutoff = stop-deadline
        due = ((cutoff+1)*30-1)//1000000
        complete = sum(t <= cutoff and u <= stop for t,u in frames) == due
        caught = stable and complete and stop-max(last,resume) >= 500000
        samples = [p for p in points if begin < start+p[0] <= stop]
        after.update(catchup_ms=max(0,last-resume)/1000 if caught else None,
                     peak_age_ms=max((age/1000 for _,age in arrivals), default=None),
                     min_pace_kbps=min(p[INDEX["pace"]] for p in samples),
                     min_window_bytes=min(p[INDEX["window"]] for p in samples),
                     below_feed_ms=sum(p[1] for p in samples if p[INDEX["pace"]] < .95*line)/1000)
        tests.append(after)
    if not tests or len(tests)*2+1 != len(phases):
        raise ValueError("Неполное расписание сбоев видео")
    caught = all(t["catchup_ms"] is not None for t in tests)
    # В контроле с сужением отдельно проверяем реакцию опоры и её конечную точность.
    # Темп короткой пробы или разгрузки может отличаться от опоры.
    shaper = {}
    # Учитываем только срезы на узком участке. Смена опоры при повторном сбое не исправляет пропуск первого сужения.
    narrow = [p for p in points if tests[0]["begin"] < p[0] and p[INDEX["capacity"]] < base[-1][INDEX["capacity"]]]
    if narrow:
        # Срез описывает полосу на прошедшем интервале. Отсчёт ведём с начала первого узкого среза.
        begin = narrow[0][0]-narrow[0][1]
        end = next(t["end"] for t in tests if t["end"] > begin)
        first_hit = next((p[0] for p in narrow if p[0] <= end and 0 < p[INDEX["safe"]] <= 1.05*p[INDEX["capacity"]]), None)
        capacity = points[-1][INDEX["capacity"]]
        tail = median(p[INDEX["safe"]] for p in points if p[0] > points[-1][0]-1000000)
        shaper = dict(shaper_ms=(first_hit-begin)/1000 if first_hit else None, shaper_tail_kbps=tail,
                      shaper_target_kbps=capacity, shaper_close=int(abs(tail-capacity) <= .05*capacity))
        if len(tests) == 2:
            shaper.update(first_catchup_ms=tests[0]["catchup_ms"], second_catchup_ms=tests[1]["catchup_ms"])
    return dict(**shaper, video_ready=int(stable), video_recovered=int(caught), video_events=len(tests),
                video_base_ms=normal/1000, video_line_kbps=line,
                catchup_ms=max(t["catchup_ms"] for t in tests) if caught else None,
                peak_age_ms=max((t["peak_age_ms"] for t in tests if t["peak_age_ms"] is not None), default=None),
                min_pace_kbps=min(t["min_pace_kbps"] for t in tests),
                min_window_bytes=min(t["min_window_bytes"] for t in tests),
                below_feed_ms=sum(t["below_feed_ms"] for t in tests))


def read_run(file):
    d = file.parent
    meta = json.loads(file.read_text())
    meta.setdefault("full", True)
    log = (d/"run.log").read_text()
    if meta["result"] or "Multipath completed: failures=0" not in log:
        return dict(**meta, error=next((x for x in log.splitlines() if "FAIL" in x),log[-220:])), [], ""
    controller = "adaptive" if "Internet controller=adaptive" in log else "bbr"
    if "Internet controller=four-state" in log or meta.get("controller", "bbr") != controller:
        raise ValueError(f"{d} — регулятор в журнале не соответствует серии")
    if controller == "adaptive":
        if meta.get("model") and f"Adaptive probe model={meta['model']}" not in log:
            raise ValueError(f"{d} — неверный вариант регулятора")
        with (d/"data.csv.events.csv").open() as f:
            meta.update(adaptive_events(csv.DictReader(f)))
    with (d/"data.csv.checks.csv").open() as f:
        checks = list(csv.DictReader(f))
        if not checks or any(c["passed"]!="1" for c in checks):
            raise ValueError(f"{d} — не пройдены проверки транспорта")
    info = {k:int(v) for k,v in re.findall(r"(\w+)=(\d+)",re.search(r"Network (end_us=.*)",log)[1])}
    with (d/"data.csv").open() as f:
        # После прогрева привязываемся к физической границе интервалов, до записи строки лога.
        first = next(x for x in csv.DictReader(f) if x["phase"]!="warmup")
    start = int(first["time_us"])-int(first["dt_us"])
    end = info["end_us"]
    rounds = d/"data.csv.rounds.csv"
    if controller == "adaptive" and (rounds.exists() or "Adaptive probe rounds file=" in log):
        with rounds.open() as f:
            meta.update(adaptive_rounds(csv.DictReader(f), start, end))
    frames, reports, drops = read_delivery(d/"delivery.csv",start,end)
    points = list(samples(d/"data.csv",frames,reports,drops,meta["source"],start))
    if not points or abs(start+points[-1][0]-end)>50000:
        raise ValueError(f"{d} — отсутствует конец измерения")
    plan = [[int(v) for v in line.split()] for line in (d/"plan.txt").read_text().splitlines()]
    # На каждом периоде синуса снова идут те же фазы. Сверяем их по порядку, без склейки циклов.
    periods = [(PHASES[phase], list(stages)) for phase, stages in groupby(plan[1:], lambda s:s[0])]
    duration = sum(s[1]*1000 for s in plan[1:])
    burst = plan[0][5]
    if any(reverse != (burst > 1) for _, reverse in drops):
        raise ValueError(f"{d} — неверное направление серийных потерь")
    if len(drops) != info["burst_drops"] or (burst > 1 and len(drops) != 3*burst):
        raise ValueError(f"{d} — неполная запись серийных потерь")
    frame_start = WARMUP_US if start else 0
    metrics = summary(points, frames, reports, meta["source"], start, frame_start, frame_start+duration, end)
    track = meta["case"] in ("2.7", "2.8", "2.9")
    if track:
        metrics.update(tracking(points))
        # Сравниваем оба спада с ровным контролем, независимо от длительности пауз и скорости разгона.
        falling = [p for p in points if p[INDEX["phase"]] in ("fall", "lower", "steady")]
        if not falling:
            raise ValueError(f"{d} — отсутствует спад или контрольный участок")
        down = tracking(falling)
        metrics.update(fall_over5_pct=down["safe_over5_pct"], fall_pace_over5_pct=down["pace_over5_pct"],
                       fall_peak_ms=max(p[INDEX["peak_ms"]] for p in falling),
                       fall_rtt_p95=percentile([p[INDEX["rtt"]] for p in falling], 95))
    if meta["mode"] in ("speed","plain") and metrics["parity"]:
        raise ValueError(f"{d} — защита включена при запрете RS")
    if metrics["missing"] < 0:
        raise ValueError(f"{d} — лишний кадр")
    metrics.update(msg_p95=info["p95_ms"], msg_p99=info["p99_ms"], msg_gap=info["gap_us"]/1000,
                   pending=info["pending"], rs_reports=len(reports), reorder=ratio(100*info["reordered"],info["originals"]),
                   first=info["first"], second=info["second"], route0=info["route0"], route1=info["route1"],
                   pause_ms=info["paused_us"]/1000, pauses=info["pauses"], burst_drops=info["burst_drops"],
                   cpu_pct=ratio(100*meta["cpu"],meta["seconds"]))
    if not meta["source"]:
        metrics.update(p95=metrics["msg_p95"],p99=metrics["msg_p99"])
    if meta["case"] in ("8.5","8.5B","8.5S","8.5L","8.9H"):
        hold_ms = sum(s[1] for phase, stages in periods if phase == "changed" for s in stages)
        hold = re.search(rf"Network hold ms={hold_ms} received=(\d+) queued_before=(\d+) queued_after=(\d+)",log)
        if not hold:
            raise ValueError(f"{d} — нет счётчиков фриза")
        received, before, after = map(int, hold.groups())
        frozen = [p for p in points if p[INDEX["phase"]] == "changed"]
        drops = sum(p[INDEX["dropped"]] for p in frozen)
        if before+received != after+drops+sum(p[INDEX["rx_packets"]] for p in frozen):
            raise ValueError(f"{d} — нарушен баланс пакетов за фриз")
        metrics.update(hold_ms=hold_ms, hold_in=received, hold_bytes=sum(p[INDEX["ingress"]] for p in frozen),
                       hold_before=before, hold_after=after, hold_drops=drops,
                       hold_retries=sum(p[INDEX["retries"]] for p in frozen), hold_timeouts=sum(p[INDEX["timeout"]] for p in frozen))
        metrics.update(thaw_summary(log))
        if meta["case"] == "8.5S" and "thaw_pending" not in metrics:
            raise ValueError(f"{d} — отсутствует замер продвижения ACK после паузы")
    phases = []
    for i, (phase, group) in enumerate(groupby(points, lambda p:p[INDEX["phase"]])):
        if i >= len(periods) or periods[i][0] != phase:
            raise ValueError(f"{d} — неожиданная фаза {phase} на участке {i+1}")
        stages = periods[i][1]
        span = sum(s[1]*1000 for s in stages)
        row = list(group)
        phases.append(dict(phase=phase, begin=row[0][0]-row[0][1], end=row[-1][0],
                           **summary(row,frames,reports,meta["source"],start,frame_start,frame_start+span)))
        if track:
            if len(stages) > 1 and [p[INDEX["capacity"]] for p in row] != [s[3] for s in stages]:
                raise ValueError(f"{d} — полоса по срезам расходится с расписанием на участке {i+1} ({phase})")
            phases[-1].update(tracking(row))
        key = meta["case"]
        if key == "11.1":
            if phase == "base":
                metrics["glitch_ready"] = phases[0]["app_pct"] >= 75 and glitch_recovery(row, phases[0]["app"])["recovery_ms"] is not None
            elif phase == "restored":
                phases[-1].update(glitch_recovery(row, phases[0]["app"]))
        recovery = key.startswith(("8.5","8.9")) and phase == "restored"
        increase = key.startswith("8.") and not key.startswith(("8.5","8.9")) and phase == "changed"
        if key.startswith("9.") or increase or recovery:
            metrics.update(ramp(row,d/"data.csv.events.csv",start))
        frame_start += span
    if len(phases) != len(periods):
        raise ValueError(f"{d} — записано {len(phases)} участков из {len(periods)}")
    if meta["case"] == "11.1":
        restored = [p["recovery_ms"] for p in phases if p["phase"] == "restored"]
        valid = [t for t in restored if t is not None]
        if not restored or phases[0]["phase"] != "base":
            raise ValueError(f"{d} — нет исходного участка или участков восстановления")
        metrics.update(episodes=len(restored), recovered=len(valid), recovery_ms=max(valid) if len(valid) == len(restored) else None)
    if meta["case"].startswith("10."):
        metrics.update(video_recovery(points, frames, phases, start))
    if sum(p["frames"] for p in phases)!=metrics["frames"] or sum(p["finished"] for p in phases)!=metrics["finished"]:
        raise ValueError(f"{d} — число кадров по фазам не совпало")
    limits = re.findall(r"Network RS threshold rtt_us=(\d+) cap_pm=(\d+) max_r64=(\d+)",log)
    return dict(**meta, **metrics, plan=plan, limits=limits), phases, encode(points)


def write_csv(path, rows):
    if not rows:
        return
    with path.open("w", newline="") as out:
        fields = list(dict.fromkeys(k for row in rows for k in row if k not in ("plan","phases","limits")))
        writer = csv.DictWriter(out,extrasaction="ignore",fieldnames=fields)
        writer.writeheader()
        writer.writerows(rows)


def build(folder, jobs=3):
    folder = Path(folder)
    files = sorted(folder.rglob("result.json"))
    if not files:
        raise ValueError(f"В {folder} нет прогонов")
    runs, phases, series = [], [], []
    with ProcessPoolExecutor(max_workers=jobs) as pool:
        for file,(run,parts,graph) in zip(files,pool.map(read_run,files)):
            run["id"] = str(file.parent.relative_to(folder))
            run["phases"] = parts
            runs.append(run)
            phases.extend(dict(id=run["id"],**p) for p in parts)
            series.append(graph)
    controllers = {(r.get("controller","bbr"),r.get("model")) for r in runs}
    if len(controllers) != 1:
        raise ValueError(f"{folder} — разные регуляторы нужно сравнивать в отдельных отчётах")
    write_csv(folder/"runs.csv",runs)
    write_csv(folder/"phases.csv",phases)
    groups = defaultdict(list)
    for r in runs:
        groups[r["case"],r["mode"],r["source"],r["load"],r["real"],r["full"]].append(r)
    table = []
    for key, group in sorted(groups.items()):
        valid = [r for r in group if not r.get("error")]
        row = dict(zip(("case","mode","source","load","real","full"),key))
        row.update(title=group[0]["title"], runs=len(group), errors=len(group)-len(valid))
        if valid:
            row["model"] = valid[0].get("model")
            for k in dict.fromkeys(k for r in valid for k in r):
                if k not in row and k not in ("seed","result","id","phases","plan","limits","affinity","controller"):
                    values = [r[k] for r in valid if isinstance(r.get(k),(float,int))]
                    row[k] = round(median(values),3) if values else None
            row["worst_p95"] = max((r["p95"] for r in valid if r["p95"]!=None),default=None)
            row["worst_gap"] = max((r["frame_gap"] or r["msg_gap"]) for r in valid)
            row["runs_exceed"] = sum(r["exceed"] for r in valid)
            row["runs_later"] = sum(r["later"] for r in valid)
            if "episodes" in row:
                times = [p["recovery_ms"] for r in valid if r["glitch_ready"] for p in r["phases"]
                         if p["phase"] == "restored" and p["recovery_ms"] is not None]
                row.update(episodes_total=sum(r["episodes"] for r in valid), recovered_total=len(times),
                           unready=sum(not r["glitch_ready"] for r in valid), worst_recovery_ms=max(times, default=None))
            if "video_events" in row:
                row["video_hits"] = sum(r["video_recovered"] for r in valid)
                if "shaper_close" in row:
                    row["shaper_hits"] = sum(r["shaper_close"] for r in valid)
                    row["shaper_reactions"] = sum(r["shaper_ms"] is not None for r in valid)
                row["video_worst_ms"] = max((r["catchup_ms"] for r in valid if r["video_recovered"]), default=None)
            if "reached" in row:
                row["hits"] = sum(r["reached"] for r in valid)
                row["stable_hits"] = sum(r["stable"] for r in valid)
                row["total_drops"] = sum(r["ramp_drops"] for r in valid)
        table.append(row)
    write_csv(folder/"medians.csv",table)
    html = Path(__file__).with_name("requirements.html").read_text()
    adaptive = next(iter(controllers))[0] == "adaptive"
    html = html.replace("__CONTROLLER__", "Адаптивный BBR" if adaptive else "Прежний BBR")
    html = html.replace("__HEADING__", "Адаптивный регулятор UDP" if adaptive else "Контрольная серия прежнего BBR")
    threshold = [r.pop("limits", []) for r in runs]
    limits = next((v for v in threshold if v), [])
    if any(v and v != limits for v in threshold):
        raise ValueError(f"{folder} — в одном отчёте разные пороги RS")
    profile = folder/"cpu"/"profile_summary.json"
    cpu = json.loads(profile.read_text()) if profile.is_file() else None
    data = json.dumps(dict(runs=runs,table=table,limits=limits,cpu=cpu),ensure_ascii=False,separators=(',',':')).replace('<','\\u003c')
    html = html.replace("__RESULTS__", data).replace("__SERIES__", json.dumps(series))
    (folder/"report.html").write_text(html)
    print(f"{folder}/report.html — {len(runs)} прогонов, {sum(bool(r.get('error')) for r in runs)} ошибок")
    return runs


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("--jobs", type=int, default=3)
    args = parser.parse_args()
    from requirements import reserve_bench
    with reserve_bench():
        build(args.folder, args.jobs)
