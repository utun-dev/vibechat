#!/usr/bin/env python3
"""Замеры ETCP. Собрать test_etcp_multipath или bench_etcp_four_state для --four-state."""
import argparse
import csv
import os
import re
import subprocess
from collections import defaultdict
from pathlib import Path
from statistics import median

TESTS = Path(__file__).resolve().parents[2] / "tests"
PATHS = ("uk london-ny atlantic pacific india japan australia reverse-800 reverse-1600 reverse-busy "
         "capacity detour jitter burst handover slow-256 slow-512 slow-1000 slow-2000 control").split()
PARITY = (0, 2, 4, 6, 8, 12)
AUTO_RS = ("rs-recovery", "rs-return64", "rs-return128")
RS_PATHS = ("rs-auto", "rs-slow", "rs-burst", "rs-far")
STEP_PATHS = ("rs-load-step", "rs-rate-step")
FEEDBACK_PATHS = STEP_PATHS + ("rs-detour-step", "rs-reverse-step", "rs-jitter-step")
EXTRA_PATHS = ("rs-ramp-step", "rs-rate-jitter")
FEEDBACK = {"none": 0, "stream": 1, "path": 2, "both": 3}


def cases(suite, path=None):
    if suite in ("load", "budget", "feedback"):
        paths = {"load": ("atlantic", "rs-auto", "plain-slow", "rs-slow"),
                 "budget": STEP_PATHS + ("plain-load-step", "plain-rate-step"), "feedback": FEEDBACK_PATHS}[suite]
        if path:
            paths = (path,)
        for name in paths:
            for loss in (20, 50):
                yield name, 0, loss
    if suite == "ack":
        for name in ("reverse-800", "reverse-1600", "reverse-busy", "slow-256", "slow-512", "slow-1000", "slow-2000",
                     "control", "atlantic", "jitter", "handover", "australia", "detour", "long-800", "long-1600", "long-8000"):
            yield name, 0, 0
        yield "ack-loss", 0, 10
    if suite == "repair":
        for name in RS_PATHS:
            for loss in {"rs-burst": (0,), "rs-far": (20,)}.get(name, (20, 50)):
                yield name, 0, loss
    if suite in ("recovery", "repair"):
        for name in AUTO_RS:
            for loss in ((0, 1) if name == "rs-recovery" else (20, 50)):
                yield name, 0, loss
    if suite in ("matrix", "internet"):
        for name in PATHS:
            yield name, 0, 0
        for loss in (1, 4):
            yield "atlantic", 0, loss
        yield "ack-loss", 0, 10
        for loss in (0, 1):
            yield "rs-recovery", 0, loss
    if suite in ("matrix", "rs"):
        for loss in (0, 10, 20, 50):
            for name in ("rs-steady", "rs-rise"):
                for r in PARITY:
                    yield name, r, loss
    if suite in ("long", "control"):
        yield "rs-rise", 0, 0
        yield "rs-rise", 8, 0
        if suite == "long":
            yield "rs-recovery", 0, 0


def run(folder, args):
    folder.mkdir(parents=True, exist_ok=False)
    binary = "./bench_etcp_four_state" if args.four_state else "./test_etcp_multipath"
    env = {k: v for k, v in os.environ.items() if not k.startswith(("UTUN_MULTIPATH_", "UTUN_TEST_REAL_TIME"))}
    if args.real:
        env["UTUN_TEST_REAL_TIME"] = "1"
    if args.rs_target_ms:
        env["UTUN_MULTIPATH_RS_TARGET_MS"] = str(args.rs_target_ms)
    if args.rs_cover_percent:
        env["UTUN_MULTIPATH_RS_COVER_PERCENT"] = str(args.rs_cover_percent)
    if args.suite == "load":
        env["UTUN_MULTIPATH_LOAD_PERCENT"] = str(args.load_percent)
    if args.rs_budget or args.suite == "feedback":
        env["UTUN_MULTIPATH_RS_BUDGET"] = "1"
        env["UTUN_MULTIPATH_QUEUE_FEEDBACK"] = str(FEEDBACK[args.queue_feedback or "both"])
    if args.noise_model:
        env.update(UTUN_MULTIPATH_NOISE_MODEL=args.noise_model, UTUN_MULTIPATH_NOISE_US=str(args.noise_us))
    timing = args.suite == "timing"
    duration = {"timing": 4000, "long": 60000, "budget": 50000, "feedback": 50000}.get(args.suite, 20000)
    env.update(UTUN_MULTIPATH_SAMPLE_MS=str(duration), UTUN_MULTIPATH_DIAG_MS="10" if timing else "100")
    failures = 0
    with (folder / "exit.txt").open("w") as status:
        for seed in range(1, args.repeat + 1):
            jobs = [(f"{case}-{seed}-{r}-{loss}", ["internet", case, str(seed), str(r), str(loss)])
                    for case, r, loss in cases(args.suite, args.path)]
            if timing:
                jobs = [(f"b{seed}", ["bidirectional"])]
            for key, command in jobs:
                base = folder / key
                env["UTUN_MULTIPATH_DIAG"] = str(base.with_suffix(".csv"))
                if timing:
                    env.update(UTUN_MULTIPATH_ATTEMPTS=str(base.with_suffix(".attempts")),
                               UTUN_MULTIPATH_FLOW=str(base.with_suffix(".flow")))
                with base.with_suffix(".log").open("w") as log:
                    result = subprocess.run([binary, *command], cwd=TESTS, env=env, stdout=log, stderr=subprocess.STDOUT)
                failures += result.returncode != 0
                print(result.returncode, key, file=status, flush=True)
                print(key, "exit", result.returncode, flush=True)
    return failures


def read(path):
    with path.open() as stream:
        for row in csv.DictReader(stream):
            yield {k: int(v) if v.lstrip("-").isdigit() else v for k, v in row.items()}


def write(path, rows):
    if not rows:
        return
    with path.open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=rows[0], lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


def total(rows, field):
    return sum(row[field] for row in rows)


def rate(rows, field):
    return round(8000 * total(rows, field) / total(rows, "dt_us"), 2)


def ack_stats(rx):
    """TIMESTAMP возвращает RX пира минус TX местных ACK с неизвестным сдвигом часов, шаг 100 мкс."""
    relative = []
    streak = {20: 0, 50: 0}
    longest = streak.copy()
    for row in rx:
        if not row.get("echo_us") or row["echo_us"] <= row["time_us"] - row["dt_us"]:
            for threshold in streak:
                streak[threshold] = 0
            continue
        if not relative:
            base, low = row["echo_tx_tb"], 0
        delta = (row["echo_tx_tb"] - base + 32768) % 65536 - 32768
        low = min(low, delta)
        relative.append(delta)
        for threshold in streak:
            streak[threshold] = streak[threshold] + 1 if delta - low > threshold * 10 else 0
            longest[threshold] = max(longest[threshold], streak[threshold])
    packets = total(rx, "ack_only_packets")
    sent = total(rx, "channel_sent_packets")
    return dict(ack_batch=round(total(rx, "ack_only_entries") / packets, 2) if packets else 0,
                reverse_mean_ms=round(total(rx, "channel_queue_sum_us") / sent / 1000, 2) if sent else 0,
                echo_slices=len(relative), echo_span_ms=(max(relative) - min(relative)) / 10 if relative else 0,
                echo_run20=longest[20], echo_run50=longest[50])


def before_input_full(rows):
    """По срезам каждые 100 мс, до первого заполнения входа ETCP в фазе changed. Пропущенные между срезами пики неизвестны."""
    prefix = []
    for row in rows:
        if row["app_count"] >= 4:  # порог produce() на стенде
            break
        prefix.append(row)
    samples = total(prefix, "bbr_samples")
    return dict(pre_full_ms=total(prefix, "dt_us") / 1000, input_full=int(len(prefix) < len(rows)),
                pre_full_startup_ms=sum(x["dt_us"] for x in prefix if x["bbr_phase"] == "STARTUP") / 1000,
                pre_full_peak_ms=max((x["channel_delay_max_since_reset_us"] for x in prefix), default=0) / 1000,
                pre_full_limited_pct=round(100 * total(prefix, "app_limited_samples") / samples, 2) if samples else None)


def slowdown_stats(log):
    """Пустые измерения отделяем от нулевого падения задержки после пробы."""
    data = {}
    for line in re.findall(r"Internet slowdown (?:begin|release|end) (.*)", log):
        data.update({key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)})
    valid = data.get("valid", 0)
    stats = dict(slowdown_started=int("t_us" in data), slowdown_valid=valid, slowdown_lower=data.get("lower", 0))
    for key in ("t_us", "base_us", "extra_us", "jitter_us", "RX_Bps", "cap_Bps", "duration_us", "sent_B", "elapsed_us", "startup", "peak_us"):
        stats[f"slowdown_{key}"] = data.get(key)
    for key in ("low_us", "drop_us"):
        stats[f"slowdown_{key}"] = data[key] if valid else None
    return stats


def summarize(path):
    name, seed, r, loss = path.stem.rsplit("-", 3)
    log = path.with_suffix(".log").read_text()
    controller = "four-state" if "Internet controller=four-state" in log else "adaptive" if "Internet controller=adaptive" in log else "bbr"
    result = re.search(r"Internet result .*?p95_ms=(\d+) max_gap_us=(\d+)", log)
    if not result or "Multipath completed:" not in log:
        raise ValueError(f"{path} — неполный прогон, см. журнал")
    rows = [x for x in read(path) if x["phase"] not in ("warmup", "before", "clean", "drain")]
    tx, rx = ([x for x in rows if x["side"] == side] for side in (0, 1))
    if name not in AUTO_RS + RS_PATHS + FEEDBACK_PATHS + EXTRA_PATHS and any(x["rs_r"] != int(r) for x in tx):
        raise ValueError(f"{path} — изменился фиксированный профиль RS")
    end = tx[-1]["time_us"]
    start = tx[0]["time_us"] - tx[0]["dt_us"]
    parity_ms = [(x["time_us"] - start) / 1000 for x in tx if x["rs_parity_bytes"]]
    tail = [x for x in tx if x["time_us"] > end - 5000000]
    repairs = {key: total(rx, key) for key in ("rs_repairs", "rs_first", "rs_active") if key in rx[0]}
    noise = re.search(r"Internet noise model=(\w+) (.*)", log)
    if noise:
        repairs["noise_model"] = noise[1]
        for key, value in re.findall(r"(\w+)=(\d+)", noise[2]):
            repairs["noisy_windows" if key == "noisy" else f"noise_{key}"] = int(value)
        repairs.update(slowdown_stats(log))
        drain = "DOWN" if controller == "bbr" else "DRAIN"
        downs = [x for x in read(Path(str(path) + ".events.csv")) if x["side"] == 0 and x["kind"] == "bbr" and
                 start <= x["time_us"] <= end and x["to"] == drain and x["from"] != drain]
        repairs["startup_queue_exits"] = sum(x["from"] == "STARTUP" and x["reason"] == "forward-queue" for x in downs)
        changed_end = max(x["time_us"] for x in tx if x["phase"] == "changed")
        repairs["changed_downs"] = sum(x["time_us"] <= changed_end for x in downs)
        # В rs-ramp-step новая опора около 205 мс. Старый минимум прямого пути даёт лишние 120 мс.
        repairs["ramp_old_base_ms"] = None
        if name == "rs-ramp-step":
            repairs["ramp_old_base_ms"] = sum(x["dt_us"] for x in rx if x["phase"] == "changed" and x["rx_ref_us"] >= 190000
                                              and x["rx_extra_us"] >= 100000 and (x["rx_marks"] & 3) == 3) / 1000
        # Длительность срезов со средним ожиданием в прямом шейпере выше 100 мс, включая сериализацию.
        repairs["queue_over_100_ms"] = sum(x["dt_us"] for x in tx
                                            if x["channel_queue_sum_us"] > 100000 * x["channel_sent_packets"]) / 1000
    source = re.search(r"Internet source kbps=(\d+)", log)
    if source:
        repairs["source_kbps"] = int(source[1])
        load = re.search(r"Internet load (.*)", log)
        if load:
            repairs.update({k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", load[1])})
            for phase in ("changed", "restored"):
                samples = [x for x in tx if x["phase"] == phase]
                if samples:
                    repairs[f"{phase}_app"] = rate(samples, "app_delta_bytes")
                    repairs[f"{phase}_parity"] = rate(samples, "rs_parity_bytes")
                    if phase == "changed":
                        repairs.update(before_input_full(samples))
    rs_line = re.search(r"Internet RS (.*)", log)
    if rs_line:
        stats = {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", rs_line[1])}
        if stats["first_repairs"] != repairs["rs_first"] or stats["unrepairable"] > stats["reports"]:
            raise ValueError(f"{path} — несогласованные счётчики восстановления")
        repairs.update(first_tx_parity_ms=stats["first_us"] / 1000, protected=stats["protected"], packets=total(tx, "data_packets"),
                       partial=stats["partial"], complete=stats["complete"], reports=stats["reports"],
                       unrepairable=stats["unrepairable"], unknown=stats["unknown"],
                       repair_ms=round(stats["repair_sum_us"] / stats["first_repairs"] / 1000, 2) if stats["first_repairs"] else 0)
        if "matched" in stats:
            matched, direct = stats["matched"], stats["direct"]
            if matched > stats["first_repairs"] or stats["observed_us"] > stats["repair_sum_us"]:
                raise ValueError(f"{path} — несогласованная выборка для проверки прогноза RS")
            transit = stats["transit_us"] / direct if direct else None
            repairs.update(matched=matched, direct=direct, direct_ms=round(transit / 1000, 2) if direct else None,
                           estimate_ms=round(stats["estimate_us"] / matched / 1000, 2) if matched else None,
                           send_ms=round(stats["send_us"] / matched / 1000, 2) if matched and "send_us" in stats else None,
                           extra_ms=round((stats["observed_us"] / matched - transit) / 1000, 2) if matched and direct else None)
            if "timely" in stats:
                acks, retries = stats["ack_count"], stats["retry_count"]
                if max(acks, retries, stats["timely"]) > matched or stats["send_us"] + stats["decode_us"] > stats["observed_us"]:
                    raise ValueError(f"{path} — несогласованные интервалы доставки RS")
                repairs.update(timely=stats["timely"], repair_acks=acks, later_retries=retries,
                               decode_ms=round(stats["decode_us"] / matched / 1000, 2) if matched else None,
                               repair_ack_ms=round(stats["ack_us"] / acks / 1000, 2) if acks else None,
                               retry_lead_ms=round(stats["retry_lead_us"] / retries / 1000, 2) if retries else None)
            if "originals" in stats:
                late = stats["originals"]
                remaining = matched - late
                estimate = stats["estimate_us"] - stats["original_estimate_us"]
                sent = stats["send_us"] - stats["original_send_us"]
                if remaining < stats["retry_count"] or min(estimate, sent) < 0:
                    raise ValueError(f"{path} — несогласованные счётчики поздних оригиналов")
                repairs.update(later_originals=late, original_lead_ms=round(stats["original_lead_us"] / late / 1000, 2) if late else None,
                               remaining_estimate_ms=round(estimate / remaining / 1000, 2) if remaining else None,
                               remaining_send_ms=round(sent / remaining / 1000, 2) if remaining else None)
    return dict(case=name, seed=int(seed), r=int(r), loss_pm=int(loss), controller=controller, elapsed_us=total(tx, "dt_us"),
                failed=sum(not c["passed"] for c in read(Path(str(path) + ".checks.csv"))),
                app=rate(tx, "app_delta_bytes"), tail_app=rate(tail, "app_delta_bytes"), reverse_app=rate(rx, "app_delta_bytes"),
                data=rate(tx, "data_tx_bytes"), retry=rate(tx, "retry_line_bytes"), parity=rate(tx, "parity_line_bytes"),
                tail_parity=rate(tail, "parity_line_bytes"), first_parity_ms=min(parity_ms, default=0), last_parity_ms=max(parity_ms, default=0),
                rx_data=rate(rx, "data_rx_bytes"), rx_parity=rate(rx, "parity_rx_bytes"),
                line=rate(tx, "wire_sent_bytes"), reverse_line=rate(rx, "wire_sent_bytes"), ack_only=rate(rx, "ack_only_wire_bytes"),
                piggy=rate(rx, "ack_piggy_bytes"), p95_ms=int(result[1]), gap_ms=int(result[2]) / 1000,
                peak_ms=max(x["channel_delay_max_since_reset_us"] for x in tx) / 1000,
                reverse_peak_ms=max(x["channel_delay_max_since_reset_us"] for x in rx) / 1000,
                lost=total(tx, "channel_lost"), dropped=total(tx, "channel_dropped"), reverse_lost=total(rx, "channel_lost"),
                reverse_dropped=total(rx, "channel_dropped"), final_r=tx[-1]["rs_r"], safe_kbps=tx[-1]["safe_Bps"] * .008,
                wait=total(tx, "rate_wait"),
                window_blocks=total(tx, "selector_window"), pacing_blocks=total(tx, "selector_pacing"), **ack_stats(rx),
                loss_rs=total(tx, "loss_rs"), loss_rto=total(tx, "loss_rto"), loss_gap=total(tx, "loss_gap"), **repairs)


def trace_rows(path, suffix):
    for row in read(path.with_suffix(suffix)):
        if row["trial"] == 3 and row["path"] == 1:  # bidirectional, оба пути, 8 Мбит/с
            yield row


def timing(path):
    groups, acks, seeds = defaultdict(list), defaultdict(list), {}
    for row in trace_rows(path, ".flow"):
        groups[row["side"]].append(row)
    for row in trace_rows(path, ".attempts"):
        if row["event"] == "ack":
            acks[row["side"]].append(row)
    for row in trace_rows(path, ".csv.events.csv"):
        if row["kind"] == "bootstrap" and row["reason"] == "seed":
            seeds[row["side"]] = row
    starts, downs = [], []
    for side, rows in groups.items():
        events = defaultdict(list)
        for row in rows:
            events[row["event"]].append(row)
        seed = seeds[side]
        # При совпадении времён чтения не пытаемся угадать пакет.
        reads = defaultdict(list)
        for row in events["read"]:
            reads[row["time_us"]].append(row)
        packets = {r["attempt"]: reads[r["time_us"]][0] for r in events["data"] if len(reads[r["time_us"]]) == 1}
        first = sorted(acks[side], key=lambda x: x["peer_rx_us"])[:6]
        if len(first) != 6 or any(x["bytes"] != 1084 for x in first):
            raise ValueError(f"{path} — стартовая пачка DATA изменилась")
        start = events["seed"][0]
        record = dict(run=path.stem, side=side, seed=seed["seed_Bps"], source="entry" if seed["entry_pair"] == "accepted" else "rx",
                      planned_us="", release_us="", read_us="", ack_rx_us="", six_Bps="")
        if all(x["attempt"] in packets for x in first):
            p = [packets[x["attempt"]] for x in first]
            if record["source"] == "entry" and first[1]["peer_rx_us"] == start["peer_rx_us"]:
                delta = first[1]["peer_rx_us"] - first[0]["peer_rx_us"]
                if delta != seed["entry_rx_gap_us"] or first[0]["peer_ack_us"] != first[1]["peer_ack_us"]:
                    raise ValueError(f"{path} — неверное сопоставление ACK")
                record.update(planned_us=p[1]["planned_us"] - p[0]["planned_us"], release_us=p[1]["sent_us"] - p[0]["sent_us"],
                              read_us=p[1]["time_us"] - p[0]["time_us"], ack_rx_us=delta)
            span = first[-1]["peer_rx_us"] - first[0]["peer_rx_us"]
            record["six_Bps"] = round(sum(x["bytes"] for x in first[1:]) * 1000000 / span)
        starts.append(record)
        sent = {x["first_serial"]: x["time_us"] for x in events["tx"]}
        for down in events["down"]:
            if not down["marks"] & 2:
                continue
            windows = [w for w in events["window"] if w["time_us"] <= down["peer_ack_us"]]
            # Первый переход в QUEUE, пока бит непрерывно установлен. Не подменять последней парой окон.
            index = len(windows)
            while index and windows[index-1]["marks"] & 2:
                index -= 1
            onset, end, label = 0, 0, "unknown"
            if 0 < index < len(windows) and windows[index-1]["high"] == 1 and windows[index]["high"] == 2:
                onset = sent.get(windows[index-1]["first_serial"], 0)
                end = sent.get(windows[index]["last_serial"], 0)
                if onset and end:
                    if not down["drain_us"]:
                        label = "initial"
                    elif onset <= down["drain_us"] + 99:
                        label = "prior-or-mixed"
                    elif not down["probe_us"]:
                        label = "cruise"
                    elif end < down["probe_us"]:
                        label = "before-probe"
                    elif onset > down["probe_us"] + 99:
                        label = "probe"
                    else:
                        label = "mixed"
            downs.append(dict(run=path.stem, side=side, down_us=down["time_us"], ack_us=down["peer_ack_us"],
                              drain_us=down["drain_us"], probe_us=down["probe_us"], first_tx=onset, last_tx=end, origin=label))
    return starts, downs


def report(folder):
    runs, starts, downs = [], [], []
    for path in sorted(folder.glob("*-*-*-*.csv")):
        if path.name.count(".") == 1:
            runs.append(summarize(path))
    for path in sorted(folder.glob("*.flow")):
        a, b = timing(path)
        starts.extend(a)
        downs.extend(b)
    if not runs and not starts:
        raise ValueError(f"В {folder} нет результатов")
    if len({(row["controller"], row.get("noise_model"), row.get("noise_initial_us")) for row in runs}) > 1:
        raise ValueError(f"{folder} — для каждого контроллера, модели и начального шума нужен отдельный каталог")
    write(folder / "startup.csv", starts)
    write(folder / "queues.csv", downs)
    write(folder / "summary.csv", runs)
    groups = defaultdict(list)
    for row in runs:
        groups[row["case"], row["r"], row["loss_pm"]].append(row)
    table = []
    for (name, r, loss), rows in groups.items():
        item = dict(case=name, r=r, loss_pm=loss, runs=len(rows), failed=total(rows, "failed"))
        for key in rows[0]:
            if key in item or key in ("seed", "elapsed_us"):
                continue
            if key in ("noise_model", "controller"):
                item[key] = rows[0][key]
                continue
            values = [x[key] for x in rows if x[key] is not None]
            item[key] = round(median(values), 3) if values else None
        table.append(item)
    write(folder / "medians.csv", table)
    print(folder, f"прогонов {len(runs)}")
    if runs and "noise_model" in runs[0]:
        drain = "DOWN" if runs[0]["controller"] == "bbr" else "DRAIN"
        print(f"Контроллер {runs[0]['controller']}, модель {runs[0]['noise_model']}, "
              f"выходов STARTUP → {drain} по прямой очереди {total(runs, 'startup_queue_exits')}")
        if runs[0]["noise_model"] in ("observe", "probe"):
            print(f"Начато {total(runs, 'slowdown_started')}, со свежим откликом {total(runs, 'slowdown_valid')}, "
                  f"со снижением задержки {total(runs, 'slowdown_lower')}")
    if starts or downs:
        print(f"Стартов {len(starts)}, входов в DOWN с QUEUE {len(downs)}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("--suite", default="matrix",
                        choices=["matrix", "internet", "rs", "recovery", "repair", "load", "budget", "feedback", "ack",
                                 "long", "control", "timing", "report"])
    parser.add_argument("--queue-feedback", choices=FEEDBACK, help="учитывать очередь STREAM, отчёт прямого пути, оба или ни один")
    parser.add_argument("--path", choices=FEEDBACK_PATHS + EXTRA_PATHS, help="выбрать один профиль для --suite feedback")
    parser.add_argument("--noise-model", choices=("base", "tx", "rx", "observe", "probe"),
                        help="в --suite feedback сравнить обработку NOISY или реакцию на снижение темпа (probe) с ожиданием (observe)")
    parser.add_argument("--noise-us", type=int, default=0, help="нижняя граница шума при входе в QUEUE, 0 сохраняет измерение")
    parser.add_argument("--rs-budget", action="store_true", help="включить регулятор STREAM в сериях load или budget с адаптивным RS")
    parser.add_argument("--load-percent", type=int, help="битрейт приложения в процентах прямого канала для --suite load (по умолчанию 60)")
    parser.add_argument("--rs-target-ms", type=int, choices=range(10, 81, 10), help="цель ожидания последнего нужного символа RS")
    parser.add_argument("--rs-cover-percent", type=int, help="минимальная доля от лучшего своевременного покрытия RS в процентах")
    parser.add_argument("--repeat", type=int, default=5)
    parser.add_argument("--four-state", action="store_true", help="использовать отдельную цель bench_etcp_four_state")
    parser.add_argument("--real", action="store_true", help="отключить ускорение часов")
    args = parser.parse_args()
    if args.repeat < 1:
        parser.error("--repeat должен быть положительным")
    if args.four_state and (args.suite in ("timing", "report") or args.noise_model not in (None, "base") or args.noise_us):
        parser.error("--four-state применим к профилям internet без дополнительных экспериментов с шумом")
    if (args.path or args.noise_model) and args.suite != "feedback":
        parser.error("--path и --noise-model поддерживаются только в --suite feedback")
    if args.noise_us and (not args.noise_model or not 0 < args.noise_us <= 100000):
        parser.error("--noise-us от 1 до 100000 требует --noise-model")
    if args.rs_budget and args.suite not in ("load", "budget", "feedback"):
        parser.error("--rs-budget поддерживается только в --suite load, budget и feedback")
    if args.queue_feedback and not args.rs_budget and args.suite != "feedback":
        parser.error("--queue-feedback требует --suite feedback либо --rs-budget")
    if args.load_percent is not None and (args.suite != "load" or not 1 <= args.load_percent <= 100):
        parser.error("--load-percent от 1 до 100 поддерживается только в --suite load")
    if args.suite == "load" and args.load_percent is None:
        args.load_percent = 60
    if args.rs_cover_percent is not None and not 1 <= args.rs_cover_percent <= 100:
        parser.error("--rs-cover-percent должен быть от 1 до 100")
    folder = args.folder.resolve()
    failures = 0 if args.suite == "report" else run(folder, args)
    report(folder)
    return int(bool(failures))


if __name__ == "__main__":
    raise SystemExit(main())
