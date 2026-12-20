#!/usr/bin/env python3
"""Графики и сводка замеров ETCP BBR. Принимает каталог с прогонами."""
import argparse
import csv
import json
from pathlib import Path
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np

ROOT = None
UNKNOWN = 2**32 - 1
GOODPUT_TARGET = 3.10
TIME_TARGET = 5.0
DELAY_TARGET = 30
COLORS = {"STARTUP": "#e7aa3b", "DRAIN": "#4b8ac6", "PROBE_RTT": "#bb82ac",
          "CRUISE": "#92ba6b", "CRUISE_PROBE": "#5a9fb5", "DOWN": "#d18841"}
REASONS = {"probe-accepted": ("Шаг принят", "#23835d", 3),
           "feedback-timeout": ("Отчёт не подтвердил шаг", "#d18841", 2),
           "probe-queue-guard": ("Шаг снят по ранней очереди", "#e27555", 2),
           "forward-queue": ("Прямая очередь", "#c23149", 1),
           "forward-loss": ("Прямые потери", "#915bb0", 1),
           "probe-loss": ("Шаг снят по потерям TX", "#766c6c", 1),
           "rtt-probe": ("Замер minRTT", "#4378ac", 0)}


def read_case(name):
    folder = ROOT / name
    meta = json.loads((folder / "trial.json").read_text())
    with (folder / "samples.csv").open(newline="") as stream:
        numeric = [{k: int(v) for k, v in row.items()} for row in csv.DictReader(stream)
                   if row.get("clock_origin_ns") and None not in row.values()]
    tx = {k: np.array([row[k] for row in numeric], dtype=np.float64) for k in numeric[0]}
    t = tx["time_ns"] / 1e9
    events = []
    with (folder / "samples.csv.events.csv").open(newline="") as stream:
        for row in csv.DictReader(stream):
            e = {key: value if key in ("from", "to", "reason", "source") else int(value) for key, value in row.items()}
            e["t"] = (e["at_tb"] * 100000 - meta["origin_ns"] - meta.get("boottime_offset_ns", 0)) / 1e9
            if events and e["link_gen"] == events[-1]["link_gen"] and e["event"] != events[-1]["event"] + 1:
                raise ValueError(f"{folder}: нарушена последовательность событий BBR у события {e['event']}")
            events.append(e)
    events = [e for e in events if 0 <= e["t"] <= t[-1]]
    assert events and events[0]["from"] == "STARTUP"
    assert np.all(np.diff(t) > 0) and all(a["t"] <= b["t"] for a, b in zip(events, events[1:]))
    with (folder / "events.csv").open("w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=events[0].keys()); writer.writeheader(); writer.writerows(events)
    rate = lambda key: (tx[key] - np.interp(t - 1, t, tx[key])) * 8e-6
    return (tx, t, events, meta, rate("wire_tx_bytes"), rate("app_rx_bytes"))


def finite_window(values):
    return np.where((values > 0) & (values < UNKNOWN), values / 1024, np.nan)


def phase_spans(events, end):
    starts = [(0.0, "STARTUP")]
    for event in events:
        if event["to"] != starts[-1][1]:
            starts.append((event["t"], event["to"]))
    ends = [t for t, _ in starts[1:]] + [end]
    return [(t, tail, phase) for (t, phase), tail in zip(starts, ends)]


def legend(ax, columns=3):
    ax.legend(loc="upper left", ncol=columns, fontsize=9, framealpha=0.93)


def plot(name, dataset, details=False):
    tx, t, events, meta, wire, good = dataset
    switching = name == "cruise"
    switch = meta.get("switch_s", 0)
    x = t - switch
    if switching:
        stop = min(x[-1], 12) if details else x[-1]
        left, right = (-1.6, stop) if details else (-5, stop)
        title = "ETCP BBR · первые шаги CRUISE" if details else "ETCP BBR · рост в CRUISE от 1 Мбит/с"
    else:
        left, right = (0, t[-1])
        title = "ETCP BBR · STARTUP под шейпером 1 Мбит/с"
    early_end = next(e["t"] for e in events if e["from"] == "STARTUP") - switch
    cruise_start = next(e["t"] for e in events if e["to"] == "CRUISE") - switch
    mask = (x >= left - 0.15) & (x <= right + 0.15)
    fig, axes = plt.subplots(4, 1, figsize=(13, 10.1), sharex=True, constrained_layout=True,
                             gridspec_kw={"height_ratios": [1.25, 1.18, 1, 0.66]})
    fig.suptitle(title, fontsize=17, fontweight="semibold")
    ax = axes[0]
    ax.plot(x[mask], wire[mask], label="Линия Ethernet TX, окно 1 с", color="tab:blue", lw=1.35)
    ax.plot(x[mask], good[mask], label="Goodput RX, окно 1 с", color="tab:green", lw=1.55)
    ax.step(x[mask], tx["pacing_Bps"][mask] * 8e-6, where="post", label="Pacing", lw=1.25, color="tab:orange")
    profile_x = [left, 0, right] if switching else [left, right]
    profile_y = [1, meta["forward_after_mbit"], meta["forward_after_mbit"]] if switching else [1, 1]
    ax.step(profile_x, profile_y, where="post", ls=":", lw=1.5, color="0.35", label="Лимит DATA")
    ax.set_ylabel("Скорость, Мбит/с"); ax.set_ylim(bottom=0); legend(ax, 4)
    if details:
        ax.set_ylim(0.5, 1.55)
    if switching:
        ax.text(0.985, 0.94, "DATA 1 → 4 Мбит/с · ACK 1 Мбит/с · RTT базы ≈ 200 мс",
                transform=ax.transAxes, ha="right", va="top", fontsize=9,
                bbox=dict(facecolor="white", alpha=0.88, edgecolor="none", pad=2))
    else:
        ax.text(0.985, 0.94, "DATA и ACK · по 1 Мбит/с · задержка 100 + 100 мс",
                transform=ax.transAxes, ha="right", va="top", fontsize=9)

    ax = axes[1]
    ax.plot(x[mask], tx["inflight_bytes"][mask] / 1024, label="Inflight", color="tab:blue", lw=1.1)
    ax.step(x[mask], tx["cwnd_bytes"][mask] / 1024, where="post", label="cwnd", color="tab:orange", lw=1.25)
    ax.step(x[mask], finite_window(tx["bbr_inflight_hi"])[mask], where="post",
            label="Подтверждённое hi", color="tab:purple", linestyle=":", lw=1.7)
    ax.set_ylabel("Окно, КиБ"); ax.set_ylim(bottom=0); legend(ax)

    ax = axes[2]
    for begin, end, phase in phase_spans(events, t[-1]):
        if phase not in ("CRUISE", "CRUISE_PROBE") and begin - switch < right and end - switch > left:
            ax.axvspan(begin - switch, end - switch, color=COLORS.get(phase, "0.5"), alpha=0.14, lw=0)
    for key, label, style, color in [("data_rtt_us", "SRTT DATA→ACK", "-", "tab:blue"),
                                      ("min_rtt_us", "minRTT", "--", "0.45")]:
        ax.plot(x[mask], np.where(tx[key][mask] > 0, tx[key][mask] / 1000, np.nan),
                style, color=color, label=label, lw=1.35)
    valid = [e for e in events if e["forward_flags"] & 1 and left <= e["t"] - switch <= right]
    ax.set_ylabel("RTT, мс")
    if valid:
        right_ax = ax.twinx()
        right_ax.scatter([e["t"] - switch for e in valid], [e["extra_us"] / 1000 for e in valid],
                         label="Прямая добавка в ACK", color="tab:red", marker=".", s=12, alpha=0.7)
        right_ax.set_ylabel("Прямая добавка, мс"); right_ax.set_ylim(bottom=0)
        markers, names = right_ax.get_legend_handles_labels()
        handles, labels = ax.get_legend_handles_labels()
        ax.legend(handles + markers, labels + names, loc="upper left", ncol=3, fontsize=9)
    else:
        legend(ax, 2)

    ax = axes[3]
    if switching:
        for reason, (_, color, lane) in REASONS.items():
            xs = [e["t"] - switch for e in events if e["reason"] == reason and left <= e["t"] - switch <= right]
            if xs:
                ax.scatter(xs, [lane] * len(xs), marker="|", color=color, s=90, linewidth=1.2)
        ax.set_yticks([0, 1, 2, 3], ["Замер minRTT", "Перегруз / потери", "Шаг не принят", "Шаг принят"], fontsize=9)
        ax.set_ylim(-0.45, 3.45); ax.set_xlabel("Секунды от повышения шейпера DATA")
    else:
        ax.set_yticks([]); ax.set_ylim(0, 1); ax.set_xlabel("Секунды от начала нагрузки")
        seen = set()
        for begin, end, phase in phase_spans(events, t[-1]):
            color = COLORS.get(phase, "0.5")
            ax.axvspan(begin, end, color=color, alpha=0.33, lw=0, label=phase if phase not in seen else None)
            seen.add(phase)
        legend(ax, 5)
    for ax in axes:
        ax.set_xlim(left, right); ax.grid(axis="y", alpha=0.2)
        if switching:
            ax.axvline(0, color="0.33", linestyle="--", lw=1)
        elif 0 <= early_end <= right:
            ax.axvline(early_end, color="#9d6417", linestyle="--", lw=1)
            ax.axvline(cruise_start, color="#4d7e3a", linestyle="--", lw=1)
    if switching and not details:
        first_queue = next((e["t"] - switch for e in events if e["reason"] == "forward-queue" and e["t"] > switch), None)
        if first_queue is not None:
            for ax in axes:
                ax.axvline(first_queue, color="#c23149", alpha=0.55, linestyle="--", lw=0.85)
            axes[3].text(first_queue + 0.6, 1.38, f"Первая очередь · {first_queue:.1f} с", fontsize=9, color="#992439",
                         bbox=dict(facecolor="white", alpha=0.86, edgecolor="none", pad=2))
    if not switching:
        axes[3].text(early_end, 0.13, f"выход {early_end:.2f} с", fontsize=8, ha="right")
        axes[3].text(cruise_start + 0.1, 0.13, f"CRUISE {cruise_start:.2f} с", fontsize=8, ha="left")
    stem = "cruise-steps" if details else "cruise-1-to-4mbit" if switching else "startup-1mbit"
    fig.savefig(ROOT / f"{stem}.png", dpi=145)
    plt.close(fig)


def summarize(dataset):
    tx, t, events, meta, wire, good = dataset
    valid_hi = tx["bbr_inflight_hi"][(tx["bbr_inflight_hi"] > 0) & (tx["bbr_inflight_hi"] < UNKNOWN)]
    startup = next(e for e in events if e["from"] == "STARTUP")
    cruise = next(e for e in events if e["to"] == "CRUISE")
    sw = meta.get("switch_s")
    after = [e for e in events if sw is not None and e["t"] > sw]
    accepted = [e for e in after if e["reason"] == "probe-accepted"]
    queues = [e for e in after if e["reason"] == "forward-queue"]
    result = dict(exit=meta.get("exit"), drops=meta.get("drops"), duration=round(float(t[-1]), 3),
                  startup_exit_s=startup["t"], startup_exit_reason=startup["reason"], first_cruise_s=cruise["t"],
                  peak_cwnd_bytes=int(max(tx["cwnd_bytes"])), peak_flight_bytes=int(max(tx["inflight_bytes"])),
                  peak_srtt_ms=float(max(tx["data_rtt_us"]) / 1000), last_min_rtt_ms=float(tx["min_rtt_us"][-1] / 1000),
                  peak_hi_bytes=int(max(valid_hi)), final_hi_bytes=int(valid_hi[-1]),
                  final_goodput_mbit=float((tx["app_rx_bytes"][-1] - np.interp(t[-1] - 10, t, tx["app_rx_bytes"])) * 8e-7),
                  peak_pacing_mbit=float(max(tx["pacing_Bps"]) * 8e-6), retries=int(tx["retries_sent"][-1]),
                  resets=int(tx["resets"][-1] - tx["resets"][0]), reinit=int(tx["reinit"][-1] - tx["reinit"][0]),
                  startup_rtt_sample_ms=startup["rtt_us"] / 1000, final_avg_wire_mbit=float(np.mean(wire[t > t[-1] - 10])))
    if sw is not None:
        reasons = {k: sum(e["reason"] == k for e in after) for k in REASONS}
        result.update(switch_s=sw, before_switch=meta["before_switch"], reasons_after_switch=reasons,
                      first_accepted=accepted[0] if accepted else None,
                      first_forward_queue=queues[0] if queues else None, last_accepted=accepted[-1] if accepted else None,
                      post_switch_peak_srtt_ms=float(max(tx["data_rtt_us"][t >= sw]) / 1000),
                      post_switch_peak_pacing_mbit=float(max(tx["pacing_Bps"][t >= sw]) * 8e-6))
    return result


def plot_legacy():
    startup = read_case("startup")
    cruise = read_case("cruise")
    result = {k: summarize(v) for k, v in [("startup", startup), ("cruise", cruise)]}
    (ROOT / "summary.json").write_text(json.dumps(result, indent=2, ensure_ascii=False) + "\n")
    plot("startup", startup)
    plot("cruise", cruise)
    plot("cruise", cruise, details=True)


def read_forward(folder, meta):
    with (folder / "samples.csv.forward").open(newline="") as stream:
        rows = np.array([(int(row["boottime_us"]), int(row["data_delay_us"])) for row in csv.DictReader(stream)
                         if row.get("boottime_us") and row.get("data_delay_us")])
    if not len(rows):
        raise ValueError(f"{folder}: нет измерений прямой задержки")
    rows = rows[np.argsort(rows[:, 0], kind="stable")]
    times = (rows[:, 0] * 1000 - meta["origin_ns"] - meta.get("boottime_offset_ns", 0)) / 1e9 - meta["switch_s"]
    baseline = float(np.median(meta["delay_probes_ms"]["fwd"]))
    delay = np.maximum(0, rows[:, 1] / 1000 - baseline)
    if np.count_nonzero(times >= 0) < 2:
        raise ValueError(f"{folder}: нет измерений после переключения")
    return times, delay


def read_pacing(folder, meta):
    path = folder / "samples.csv.pace"
    if not path.is_file():
        return None
    with path.open(newline="") as stream:
        rows = np.array([(int(r["boottime_us"]), int(r["pacing_Bps"]), int(r["safe_Bps"]), int(r["target_Bps"]))
                         for r in csv.DictReader(stream) if r.get("target_Bps")])
    if not len(rows):
        return None
    times = (rows[:, 0] * 1000 - meta["origin_ns"] - meta.get("boottime_offset_ns", 0)) / 1e9 - meta["switch_s"]
    return times, rows[:, 1], rows[:, 2], rows[:, 3]


def rise_time(times, goodput):
    # 11 отсчётов через 0,1 с покрывают полную секунду после пересечения порога.
    for i, t in enumerate(times[:-10]):
        if np.all(goodput[i:i + 11] >= GOODPUT_TARGET):
            return round(float(t), 1)
    return None


def summarize_trial(folder, scenario):
    dataset = read_case(folder.relative_to(ROOT))
    tx, t, events, meta, _, _ = dataset
    sw = meta["switch_s"]
    times = np.arange(0, t[-1] - sw, 0.1)
    goodput = (np.interp(sw + times, t, tx["app_rx_bytes"]) - np.interp(sw + times - 1, t, tx["app_rx_bytes"])) * 8e-6
    ft, extra = read_forward(folder, meta)
    in_load = (ft >= 0) & (ft <= t[-1] - sw)
    if not np.any(in_load):
        raise ValueError(f"{folder}: замер прямой задержки не пересекается с нагрузкой")
    baseline_rtt_ms = meta["before_switch"]["min_rtt_us"] / 1000
    if not 1 <= baseline_rtt_ms <= 2000:
        raise ValueError(f"{folder}: нет достоверного minRTT перед переключением")
    peak_ms = float(np.max(extra[in_load]))
    limit_ms = baseline_rtt_ms * DELAY_TARGET / 100
    duration = t[-1] - sw
    span = np.maximum(0, np.minimum(ft[1:], duration) - np.maximum(ft[:-1], 0))
    # Большой промежуток без DATA не даёт информации о задержке в этот период.
    excess_s = float(span[(extra[:-1] > limit_ms) & (np.diff(ft) <= 0.25)].sum())
    unknown_s = float(span[np.diff(ft) > 0.25].sum())
    queues = [i for i, e in enumerate(events) if e["t"] >= sw and e["reason"] in ("forward-queue", "forward-loss")
              and e["to"] == "DOWN"]
    recovery = []
    for i in queues:
        end = next((e["t"] for e in events[i + 1:] if e["to"] == "CRUISE"), None)
        if end is not None:
            recovery.append(end - events[i]["t"])
    drops = sum(sum(counters.values()) for counters in meta.get("drops", {}).values())
    reset = int(tx["resets"][-1] - tx["resets"][0] + tx["reinit"][-1] - tx["reinit"][0])
    status = "PASS" if meta.get("exit") == 0 and not meta.get("error") and not drops and not reset else "FAIL"
    row = dict(scenario=scenario, trial=folder.name, step_pct=meta["max_step_pct"], budget_pct=meta["budget_pct"],
               shape=meta.get("shape", "step"),
               status=status, exit=meta.get("exit"), drops=drops, resets_reinit=reset, retries=int(tx["retries_sent"][-1]),
               rise_s=rise_time(times, goodput) if scenario == "rise" else None,
               goodput_5_mbit=round(float(np.interp(5, times, goodput)), 3),
               goodput_final_mbit=round(float(np.mean(goodput[times > times[-1] - 10])), 3),
               peak_extra_ms=round(peak_ms, 2), peak_extra_pct=round(100 * peak_ms / baseline_rtt_ms, 2),
               p95_extra_ms=round(float(np.percentile(extra[in_load], 95)), 2),
               extra_over_30_s=round(excess_s, 3), delay_unknown_s=round(unknown_s, 3), overloads=len(queues),
               max_drain_s=round(max(recovery), 3) if recovery else None, unfinished_drains=len(queues) - len(recovery),
               error=meta.get("error"))
    return row, (dataset, times, goodput, ft, extra, limit_ms, read_pacing(folder, meta))


def profile(row):
    return row["step_pct"], row["budget_pct"], row["shape"]


def profile_label(key):
    step, budget, shape = key
    if shape == "adaptive":
        return "Adaptive BBR"
    return f"{step}% / {budget}%" if shape == "step" else f"{step}% / {budget}% · {shape}"


def plot_trials(scenario, trials, zoom=False):
    profiles = sorted({profile(row) for row, _ in trials})
    fig, grid = plt.subplots(len(profiles), 3, squeeze=False, figsize=(15, 2.45 * len(profiles)),
                             sharex=True, sharey="col", constrained_layout=True)
    fig.suptitle({"rise": "DATA 1 → 4 Мбит/с", "steady": "DATA 1 → 1 Мбит/с", "fall": "DATA 4 → 1 Мбит/с"}[scenario])
    for key, axes in zip(profiles, grid):
        axes[0].set_ylabel(f"{profile_label(key)}\nМбит/с")
        for row, trace in trials:
            if profile(row) != key:
                continue
            (tx, t, events, meta, _, _), times, goodput, ft, extra, limit_ms, pacing = trace
            sw = meta["switch_s"]
            right = 12 if zoom else 60
            mask = (ft >= -1) & (ft <= min(right, t[-1] - sw))
            # Пики прямой задержки сохраняем даже при полном масштабе 60 с.
            axes[0].plot(times[times <= right], goodput[times <= right], color="tab:green", alpha=0.58, lw=1.1)
            pt, rate = pacing[:2] if pacing is not None else (t - sw, tx["pacing_Bps"])
            sel = (pt >= -1.2) & (pt <= right)
            axes[0].step(pt[sel], rate[sel] * 8e-6, where="post", color="tab:orange", alpha=0.45, lw=0.9)
            axes[1].plot(ft[mask], extra[mask], color="tab:blue", alpha=0.48, lw=0.65)
            axes[1].axhline(limit_ms, color="0.35", ls=":", lw=0.8, alpha=0.5)
            for reason, (_, color, lane) in REASONS.items():
                xs = [e["t"] - sw for e in events if e["reason"] == reason]
                axes[2].scatter(xs, [lane] * len(xs), marker="|", color=color, alpha=0.54, s=48, linewidths=0.8)
        axes[2].set_yticks([0, 1, 2, 3], ["RTT", "Перегруз", "Отмена", "Подтверждён"])
        for ax in axes:
            ax.axvline(0, color="0.45", ls=":", lw=0.9)
            ax.grid(axis="x", alpha=0.2)
            ax.set_xlim(-1, 12 if zoom else 60)
        if scenario == "rise":
            axes[0].axhline(GOODPUT_TARGET, color="0.35", ls=":", lw=0.8)
            axes[0].axvline(TIME_TARGET, color="0.25", ls="--", lw=0.9)
    for ax, title in zip(grid[0], ("Goodput (зелёный), pacing (оранжевый)", "Прямая добавка, мс · пунктир +30% RTT", "События BBR")):
        ax.set_title(title, fontsize=11)
    for ax in grid[-1]:
        ax.set_xlabel("Секунды от отметки переключения")
    fig.savefig(ROOT / f"{scenario}-{'12s' if zoom else 'traces'}.png", dpi=140)
    plt.close(fig)


def plot_ramps(trials):
    """По одному принятому шагу не меньше 10% с полной записью pacing на каждый профиль."""
    fig, ax = plt.subplots(figsize=(10, 5), constrained_layout=True)
    plotted = set()
    for row, trace in trials:
        key = profile(row)
        if key in plotted or trace[-1] is None or row["status"] != "PASS":
            continue
        _, _, events, meta, _, _ = trace[0]
        t, rate, safe, target = trace[-1]
        sw = meta["switch_s"]
        for start, finish in zip(events, events[1:]):
            if start["to"] != "CRUISE_PROBE" or start["t"] < sw or finish["reason"] != "probe-accepted":
                continue
            zero = start["t"] - sw
            sel = (t >= zero) & (t <= finish["t"] - sw) & (target > safe) & (rate <= target)
            if not np.any(sel) or not np.any(rate[sel] == target[sel]) or np.max(target[sel] / safe[sel]) < 1.10:
                continue
            x = (t[sel] - zero) * 1000
            y = (rate[sel] - safe[sel]) * 100 / (target[sel] - safe[sel])
            ax.step([0, *x, max(120, x[-1])], [0, *y, y[-1]], where="post", label=profile_label(key))
            plotted.add(key)
            break
    if plotted:
        ax.set(title="Отправка внутри одной подтверждённой пробы", xlabel="После открытия пробы, мс",
               ylabel="Применённая доля пробной прибавки, %", xlim=(0, 120), ylim=(-3, 104))
        ax.legend()
        ax.grid(alpha=0.2)
        fig.savefig(ROOT / "ramp-shapes.png", dpi=155)
    plt.close(fig)


def plot_tradeoff(rows):
    rows = [r for r in rows if r["scenario"] == "rise" and r["status"] == "PASS"]
    if not rows:
        return
    fig, ax = plt.subplots(figsize=(11, 6), constrained_layout=True)
    times = [r["rise_s"] for r in rows if r["rise_s"] is not None]
    censored = max(times + [TIME_TARGET]) + 3
    for idx, key in enumerate(sorted({profile(r) for r in rows})):
        subset = [r for r in rows if profile(r) == key]
        color = plt.get_cmap("tab10")(idx)
        x = [r["rise_s"] if r["rise_s"] is not None else censored for r in subset]
        y = [r["peak_extra_pct"] for r in subset]
        ax.scatter(x, y, color=color, s=42, alpha=0.88, label=profile_label(key))
        ax.plot(np.median(x), np.median(y), marker="+", color=color, ms=13, mew=1.6)
    if any(r["rise_s"] is None for r in rows):
        ticks = [tick for tick in ax.get_xticks() if 0 <= tick < censored - 1]
        ax.set_xticks(ticks + [censored], [f"{tick:g}" for tick in ticks] + ["не достигнуто"])
    ax.axvline(TIME_TARGET, color="0.3", ls="--")
    ax.axhline(DELAY_TARGET, color="0.3", ls="--")
    ax.set(title="Разгон 1 → 4 Мбит/с · каждый маркер — один прогон",
           xlabel="До устойчивого goodput 3,10 Мбит/с, с", ylabel="Пик прямой добавки, % базового RTT")
    ax.legend(title="Макс. шаг / бюджет пробы", ncols=2)
    ax.grid(alpha=0.2)
    fig.savefig(ROOT / "tradeoff.png", dpi=165)
    plt.close(fig)


def plot_matrix():
    rows = []
    for scenario in ("rise", "steady", "fall"):
        trials = []
        results = ROOT / scenario
        folders = {p.parent for p in results.glob("*/trial.json")} | {p.with_suffix("") for p in results.glob("*.log")}
        for folder in sorted(folders):
            try:
                row, trace = summarize_trial(folder, scenario)
                trials.append((row, trace))
            except (OSError, ValueError, KeyError, IndexError, AssertionError, StopIteration) as exc:
                log = folder.with_suffix(".log")
                runner = log.read_text(errors="replace").strip().splitlines()[-1:] if log.is_file() else []
                error = str(exc) or type(exc).__name__
                row = dict(scenario=scenario, trial=folder.name, status="FAIL", error=" | ".join([error, *runner]))
                print(f"{scenario}/{folder.name}: {row['error']}", file=sys.stderr)
            rows.append(row)
        if trials:
            plot_trials(scenario, trials)
            if scenario == "rise":
                plot_trials(scenario, trials, zoom=True)
                plot_ramps(trials)
    if not rows:
        raise ValueError(f"{ROOT}: нет прогонов")
    keys = list(dict.fromkeys(key for row in rows for key in row))
    with (ROOT / "matrix.csv").open("w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=keys)
        writer.writeheader()
        writer.writerows(rows)
    (ROOT / "matrix.json").write_text(json.dumps(rows, indent=2, ensure_ascii=False) + "\n")
    plot_tradeoff(rows)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    ROOT = parser.parse_args().out.resolve()
    if (ROOT / "rise").is_dir():
        plot_matrix()
    else:
        plot_legacy()
