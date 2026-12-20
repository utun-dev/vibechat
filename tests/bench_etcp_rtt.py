#!/usr/bin/env python3
"""Изолированный замер ETCP. Сборка: make -C tests bench_etcp_throughput.

Запуск: python3 tests/bench_etcp_rtt.py OUTPUT. Linux, user/net namespace, iproute2,
nftables. --smoke проверяет короткий цикл, --analyze-only строит отчёт по готовым данным.
--diagnose-loss отделяет потери по направлениям с окном источника 65536 сообщений.
Для графиков нужны numpy и matplotlib. Все команды настройки сети идут только в unshare.
"""
import argparse
from bisect import bisect_left
import csv
import hashlib
import json
import os
from pathlib import Path
import platform
import random
import re
import shutil
import signal
import socket
import statistics
import subprocess
import sys
import time


ADDR = ("127.0.0.1", "127.0.0.2")
# Окна сравнения зафиксированы и не зависят от дефолта ядра.
PROFILES = {"unlimited": (0, 1 << 20), "line-20": (20, 1 << 20), "window-8": (0, 8 << 20)}
NS = 10**9
RTT_MS = 300
LOSS_BLOCK = 500
LOSS_PERIOD = 50_000
PAUSE_MS = 20
DEFAULT_CWND = 8 << 20
BENCH = Path(__file__).with_name("bench_etcp_throughput").resolve()


def cmd(*args, rules=None):
    p = subprocess.run(args, input=rules, text=True, capture_output=True, timeout=10)
    if p.returncode:
        raise RuntimeError(f"{' '.join(args)} exit={p.returncode}\n{p.stderr}")
    return p.stdout


def save_json(path, data):
    temporary = path.with_suffix(path.suffix + ".tmp")
    temporary.write_text(json.dumps(data, ensure_ascii=False, indent=2) + "\n")
    temporary.replace(path)


def configure_path(delay, rate):
    interfaces = json.loads(cmd("ip", "-j", "link", "show"))
    uid_map = Path("/proc/self/uid_map").read_text().split()
    if (uid_map == ["0", "0", "4294967295"] or len(interfaces) != 1
            or interfaces[0]["ifname"] != "lo" or "UP" in interfaces[0]["flags"]):
        raise RuntimeError("Refusing to configure the network outside a fresh user/net namespace; use unshare -Urn")
    cmd("ip", "link", "set", "lo", "up")
    if not delay:
        return
    # На lo ядро уже учло Ethernet-заголовок (14 Б). Добавляем FCS и 20 байт времени на линии.
    # Общая таблица для netem и TBF с шагом в байт. При смене дочернего qdisc сохраняется.
    cmd("tc", "qdisc", "add", "dev", "lo", "root", "handle", "1:",
        "stab", "overhead", "24", "mpu", "84", "mtu", "2047", "tsize", "2048",
        "prio", "bands", "2", "priomap", *(["0"] * 16))
    for i, addr in enumerate(ADDR, 1):
        args = ["tc", "qdisc", "add", "dev", "lo", "parent", f"1:{i}", "handle", f"{i}0:",
                "netem", "limit", "16384", "delay", f"{delay}ms"]
        if rate:
            args += ["rate", f"{rate}mbit"]
        cmd(*args)
        cmd("tc", "filter", "add", "dev", "lo", "parent", "1:", "protocol", "ip", "pref", f"{i}0",
            "u32", "match", "ip", "dst", f"{addr}/32", "flowid", f"1:{i}")


def one_way_probes():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as left, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as right:
        left.bind((ADDR[0], 0))
        right.bind((ADDR[1], 0))
        directions = {}
        for name, tx, rx in [("fwd", left, right), ("rev", right, left)]:
            rx.settimeout(2)
            samples = []
            for i in range(5):
                payload = bytes([i])
                start = time.monotonic_ns()
                tx.sendto(payload, rx.getsockname())
                actual, source = rx.recvfrom(1024)
                samples.append((time.monotonic_ns() - start) / 1e6)
                if actual != payload or source != tx.getsockname():
                    raise RuntimeError(f"Incorrect probe {name} data={actual!r} source={source}")
            directions[name] = samples
        return directions


def loss_pattern(seed):
    """По одной пачке каждого размера в случайных местах каждого блока из 500 UDP."""
    rng = random.Random(seed)
    drops = []
    for base in range(0, LOSS_PERIOD, LOSS_BLOCK):
        lengths = [1, 2, 3, 4]
        rng.shuffle(lengths)
        # Упаковываем пачки в отсортированные точки с обязательным промежутком, включая границы блока.
        anchors = sorted(rng.sample(range(1, LOSS_BLOCK - sum(lengths)), len(lengths)))
        offset = base
        for anchor, length in zip(anchors, lengths):
            drops.extend(range(offset + anchor, offset + anchor + length))
            offset += length
    return drops


def prepare_loss(seed, directory, direction):
    patterns = {name: loss_pattern(seed * 2 + i) if direction in (name, "both") else []
                for i, name in enumerate(("fwd", "rev"))}
    lines = ["table ip etcp_bench {", "  chain input { type filter hook input priority filter; policy accept; }"]
    for name, drops in patterns.items():
        lines += [f"  counter {name}_seen {{}}", f"  counter {name}_drop {{}}",
                  f"  chain loss_{name} {{", f"    counter name {name}_seen"]
        if drops:
            lines.append(f"    numgen inc mod {LOSS_PERIOD} {{ " + ", ".join(map(str, drops)) + " } counter name "
                         f"{name}_drop drop")
        lines.append("  }")
    lines.append("}")
    path = directory / "loss.nft"
    path.write_text("\n".join(lines) + "\n")
    cmd("nft", "-f", str(path))
    return patterns


def loss_on():
    # INPUT после netem: OUTPUT drop мог бы вернуть EPERM отправителю и инициировать локальный повтор.
    cmd("nft", "-f", "-", rules="\n".join(
        f"add rule ip etcp_bench input ip daddr {addr} ip protocol udp jump loss_{name}"
        for addr, name in zip(reversed(ADDR), ("fwd", "rev"))
    ) + "\n")


def loss_off():
    cmd("nft", "flush", "chain", "ip", "etcp_bench", "input")


def check_loss(patterns):
    state = json.loads(cmd("nft", "-j", "list", "counters", "table", "ip", "etcp_bench"))
    counts = {row["counter"]["name"]: row["counter"]["packets"] for row in state["nftables"] if "counter" in row}
    result = {}
    for name, pattern in patterns.items():
        seen, dropped = counts[f"{name}_seen"], counts[f"{name}_drop"]
        cycles, remainder = divmod(seen, LOSS_PERIOD)
        expected = cycles * len(pattern) + bisect_left(pattern, remainder)
        result[name] = {"seen": seen, "dropped": dropped, "expected": expected, "enabled": bool(pattern),
                        "percent": 100 * dropped / seen if seen else 0}
    return result


def network_snapshot():
    headers, values = (line.split()[1:] for line in Path("/proc/net/snmp").read_text().splitlines() if line.startswith("Udp:"))
    return {"qdisc": json.loads(cmd("tc", "-s", "-j", "-d", "qdisc", "show", "dev", "lo")), "udp": dict(zip(headers, map(int, values)))}


def accidental_drops(initial, final):
    before = {row["handle"]: row.get("drops", 0) for row in initial["qdisc"]}
    qdrops = {row["handle"]: row.get("drops", 0) - before.get(row["handle"], 0) for row in final["qdisc"]}
    udp = {k: final["udp"][k] - initial["udp"][k] for k in ("InErrors", "RcvbufErrors", "SndbufErrors")}
    return {"qdisc": qdrops, "udp": udp}


def wait_for_origin(path, proc):
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline and proc.poll() is None:
        if path.exists():
            with path.open(newline="") as stream:
                row = next(csv.DictReader(stream), None)
            if row and row.get("clock_origin_ns"):
                return int(row["clock_origin_ns"])
        time.sleep(0.02)
    raise RuntimeError(f"First sample missing: {path} (status={proc.poll()})")


def wait_until(target, proc):
    while proc.poll() is None:
        remain = (target - time.monotonic_ns()) / NS
        if remain <= 0:
            return True
        time.sleep(min(remain, 0.1))
    return False


def loss_invalid(counters):
    return any(not row["seen"] or row["dropped"] != row["expected"] or
               (row.get("enabled", True) and not row["dropped"]) for row in counters.values())


def trial(directory, profile, clean, lossy, seed, direction, app_window, bench):
    rate, cap = PROFILES.get(profile, (0, 0))
    delay = 0 if profile == "zero" else RTT_MS // 2
    configure_path(delay, rate)
    probes = one_way_probes()
    if any(abs(statistics.median(x) - delay) > 10 for x in probes.values()):
        raise RuntimeError(f"One-way delay differs from {delay} ms: {probes!r}")
    patterns = prepare_loss(seed, directory, direction) if lossy else None
    info = {"profile": profile, "clean_seconds": clean, "loss_seconds": lossy, "seed": seed,
            "loss_direction": direction, "app_window": app_window,
            "one_way_ms": delay, "rate_mbit": rate, "cwnd": cap or DEFAULT_CWND, "delay_probes_ms": probes,
            "netns": os.readlink("/proc/self/ns/net"), "initial_network": network_snapshot()}
    meta = directory / "trial.json"
    save_json(meta, info)
    env = dict(os.environ)
    for key in ("UTUN_BENCH_CWND", "UTUN_BENCH_ETCP_DEBUG"):
        env.pop(key, None)
    if cap:
        env["UTUN_BENCH_CWND"] = str(cap)
    if env.get("UTUN_BENCH_ETCP_INFO"):
        info["etcp_info"] = True
    if env.get("UTUN_BENCH_ETCP_INFO") or bench != BENCH:
        info["bench_sha256"] = hashlib.sha256(bench.read_bytes()).hexdigest()
    path = directory / "samples.csv"
    args = [str(bench), "4", "1200", str(app_window), str(clean + lossy), "4", str(path)]
    info["command"] = args
    with (directory / "bench.log").open("w") as log:
        proc = subprocess.Popen(args, env=env, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
        active = False
        try:
            origin = wait_for_origin(path, proc)
            if patterns:
                if not wait_until(origin + clean * NS, proc):
                    raise RuntimeError(f"Benchmark exited before loss phase: {proc.returncode}")
                before = time.monotonic_ns()
                loss_on()
                active = True
                after = time.monotonic_ns()
                info["loss_on_s"] = ((before + after) // 2 - origin) / NS
                info["loss_switch_ms"] = (after - before) / 1e6
                save_json(meta, info)
                wait_until(origin + (clean + lossy) * NS, proc)
                loss_off()
                active = False
                info["loss"] = check_loss(patterns)
            info["exit"] = proc.wait(timeout=clean + lossy + 45)
        finally:
            if proc.poll() is None:
                os.killpg(proc.pid, signal.SIGKILL)
                proc.wait()
            if active:
                loss_off()
            time.sleep(0.4)  # Выпустить служебные UDP, оставшиеся в netem после остановки.
            info["final_network"] = network_snapshot()
            info["accidental_drops"] = accidental_drops(info["initial_network"], info["final_network"])
            save_json(meta, info)
    dropped = info["accidental_drops"]
    errors = [] if info["exit"] == 0 else [f"exit={info['exit']}"]
    if any(value for layer in dropped.values() for value in layer.values()):
        errors.append(f"unexpected drops {dropped}")
    if patterns and loss_invalid(info["loss"]):
        errors.append(f"loss sequence mismatch {info['loss']}")
    with (directory / "bench.log").open() as stream:
        for line in stream:
            if "GAP commit invalid" in line or "invalid local ACK_REPEAT commit" in line:
                errors.append(f"ETCP feedback accounting: {line.strip()}")
                break
    if errors:
        raise RuntimeError(f"{directory.name}: {'; '.join(errors)}; see {meta} and bench.log")
    print(f"PASS {directory.name} delay_ms={delay} rate_mbit={rate} bbr_max_cwnd={info['cwnd']} loss={info.get('loss', {})}", flush=True)


def run_series(directory, clean, loss, smoke, diagnose, bench):
    for binary in ("ip", "tc", "nft", "unshare"):
        if not shutil.which(binary):
            raise RuntimeError(f"Missing tool {binary}")
    if not bench.is_file():
        raise RuntimeError("Run make -C tests bench_etcp_throughput first")
    directory.mkdir(parents=True)
    root = Path(__file__).resolve().parents[1]
    revision = cmd("git", "-C", str(root), "rev-parse", "HEAD").strip() if (root / ".git").exists() else None
    save_json(directory / "run.json", {"git_head": revision, "kernel": platform.release(), "host": platform.machine(),
              "affinity": sorted(os.sched_getaffinity(0)), "bench_sha256": hashlib.sha256(bench.read_bytes()).hexdigest(),
              "clean_seconds": clean, "loss_seconds": loss, "smoke": smoke, "diagnose_loss": diagnose})
    runs = [("zero", "zero", 0, 3, 0, "both", 8192)] if not diagnose else []
    if smoke:
        runs += [("line-20", "line-20", 1, 5, 8, "both", 8192)]
    elif diagnose:
        for repeat, order in enumerate((("rev", "fwd", "both"), ("both", "fwd", "rev")), 1):
            runs += [(name, "window-8", repeat, clean, loss, name, 65536) for name in order]
    else:
        order = list(PROFILES)
        for repeat in range(1, 4):
            runs += [(name, name, repeat, clean, loss, "both", 8192) for name in order]
            order = order[1:] + order[:1]
    failures = []
    env = dict(os.environ)
    env.pop("UTUN_BENCH_ETCP_INFO", None)
    for name, profile, repeat, clean_s, loss_s, direction, window in runs:
        run = directory / f"{name}-r{repeat}"
        run.mkdir()
        args = ["unshare", "-Urn", sys.executable, str(Path(__file__).resolve()), str(run), "--trial",
                profile, str(clean_s), str(loss_s), str(719 + repeat),
                "--loss-direction", direction, "--app-window", str(window), "--bench", str(bench)]
        if subprocess.run(args, env=env).returncode:
            failures.append(run.name)
    if failures:
        raise RuntimeError(f"Invalid trials: {', '.join(failures)}. See {directory}")


def read_samples(path, np):
    with path.open(newline="") as stream:
        rows = list(csv.DictReader(stream))
    if not rows or any(None in row or None in row.values() for row in rows):
        raise RuntimeError(f"Missing/incomplete samples in {path}")
    return {key: np.array([int(row[key]) for row in rows], dtype=np.int64) for key in rows[0]}


def sample_delta(values, times, start, end, np):
    return float(np.interp(end, times, values) - np.interp(start, times, values))


def event_rows(path, origin, end):
    with path.open(newline="") as stream:
        for row in csv.DictReader(stream):
            start = (int(row["start_ns"]) - origin) / NS
            stop = (int(row["end_ns"]) - origin) / NS
            length = (int(row["end_ns"]) - int(row["start_ns"])) / 1e6
            if 0 <= start <= stop <= end:
                yield row["kind"], row["cause"], start, stop, length


def trial_metrics(directory, np):
    info = json.loads((directory / "trial.json").read_text())
    dropped = info.get("accidental_drops")
    if info.get("exit") != 0 or dropped is None or any(v for layer in dropped.values() for v in layer.values()):
        raise RuntimeError(f"Invalid sample in {directory}, see trial.json")
    log = (directory / "bench.log").read_text()
    result = re.search(r"^RESULT .*total_sent=(\d+) total_received=(\d+) retrans=(\d+) resets=(\d+)", log, re.M)
    if not result or result[1] != result[2] or int(result[4]) or "PASS: all payloads verified" not in log:
        raise RuntimeError(f"Delivery/ACK validation failed in {directory}, see bench.log")
    tx = read_samples(directory / "samples.csv", np)
    rx = read_samples(directory / "samples.csv.rx", np)
    origin = tx["clock_origin_ns"][0]
    t, rt = tx["time_ns"] / NS, (rx["monotonic_ns"] - origin) / NS
    clean, loss = info["clean_seconds"], info["loss_seconds"]
    if t[0] != 0 or np.any(np.diff(t) <= 0) or np.any(np.diff(rt) <= 0) or t[-1] < clean + loss:
        raise RuntimeError(f"Invalid monotonic timestamps in {directory}")
    if np.any(tx["links_up"] != 1) or np.any(tx["resets"] != tx["resets"][0]) or np.any(tx["max_cwnd_bytes"] != info["cwnd"]):
        raise RuntimeError(f"Not a continuous single-link session or incorrect cwnd in {directory}")
    if loss and loss_invalid(info["loss"]):
        raise RuntimeError(f"Loss counters do not match profile in {directory}")
    split = info.get("loss_on_s", clean)
    load_end = clean + loss
    grid = np.arange(10 * load_end + 1) / 10
    tx_grid = np.interp(grid, t, tx["wire_tx_bytes"])
    good_grid = np.interp(grid, t, tx["app_rx_bytes"])
    tx_roll = (tx_grid[10:] - tx_grid[:-10]) * 8e-6
    good_roll = (good_grid[10:] - good_grid[:-10]) * 8e-6
    roll_t = grid[10:]
    all_events = list(event_rows(directory / "samples.csv.pauses", origin, load_end))
    events = [e for e in all_events if e[4] >= PAUSE_MS]
    metrics = {"trial": directory.name, "profile": info["profile"], "loss_direction": info.get("loss_direction", "both"),
               "app_window": info.get("app_window", 8192)}
    window = min(10, clean)
    clean_rate = sample_delta(tx["app_rx_bytes"], t, clean - window, clean, np) * 8e-6 / window
    metrics["clean_mbit"] = clean_rate
    metrics["clean_peak_1s_mbit"] = float(max(good_roll[roll_t <= clean]))
    after_startup = t[(tx["bbr_mode"] > 0) & (t <= clean)]
    metrics["startup_exit_s"] = float(after_startup[0]) if len(after_startup) else None
    metrics["time_to_90_s"] = None
    for i, goodput in enumerate(good_roll):
        if i + 10 >= len(roll_t) or roll_t[i + 10] > clean:
            break
        if goodput >= 0.9 * clean_rate and min(good_roll[i:i + 11]) >= 0.9 * clean_rate:
            metrics["time_to_90_s"] = float(roll_t[i])
            break
    late = (t >= clean - window) & (t <= clean)
    metrics["cwnd_at_cap_percent"] = float(100 * np.mean(tx["cwnd_bytes"][late] >= info["cwnd"]))
    for cycle, name in [(0, "probe_up"), (2, "cruise")]:
        sel = late & (tx["bbr_mode"] == 2) & (tx["bbr_cycle"] == cycle)
        for key in ("cwnd_bytes", "inflight_bytes"):
            metrics[f"clean_{name}_{key}"] = round(float(np.median(tx[key][sel]))) if np.any(sel) else None
    rtts = tx["min_rtt_us"][late & (tx["min_rtt_us"] > 0)]
    metrics["min_rtt_ms"] = float(np.median(rtts) / 1000) if len(rtts) else None
    metrics["clean_wire_mbit"] = sample_delta(tx["wire_tx_bytes"], t, clean - window, clean, np) * 8e-6 / window
    for role in ("tx", "rx"):
        metrics[f"clean_{role}_cpu_pct"] = sample_delta(tx[f"{role}_cpu_ns"], t, clean - window, clean, np) / (window * NS) * 100
    def feedback_metrics(phase, start, end):
        for values, times, keys in [(tx, t, ("fresh_attempt_acks", "ack_repeat_acks", "ack_repeat_acked_bytes")),
                                    (rx, rt, ("ack_repeat_sections", "ack_repeat_wire_bytes", "ack_wire_tx_bytes"))]:
            for key in keys:
                if key in values:
                    metrics[f"{phase}_{key}"] = round(sample_delta(values[key], times, start, end, np))

    feedback_metrics("clean", clean - window, clean)
    if clean >= 20:
        a = sample_delta(tx["app_rx_bytes"], t, clean - 10, clean - 5, np)
        b = sample_delta(tx["app_rx_bytes"], t, clean - 5, clean, np)
        metrics["clean_halves_difference_percent"] = 200 * abs(a - b) / (a + b) if a + b else None
    if loss:
        feedback_metrics("loss", split, load_end)
        window = min(10, loss)
        metrics["whole_loss_mbit"] = sample_delta(tx["app_rx_bytes"], t, split, load_end, np) * 8e-6 / (load_end - split)
        metrics["whole_loss_wire_mbit"] = sample_delta(tx["wire_tx_bytes"], t, split, load_end, np) * 8e-6 / (load_end - split)
        metrics["loss_mbit"] = sample_delta(tx["app_rx_bytes"], t, load_end - window, load_end, np) * 8e-6 / window
        metrics["loss_wire_mbit"] = sample_delta(tx["wire_tx_bytes"], t, load_end - window, load_end, np) * 8e-6 / window
        for name in ("fresh_data", "retry_data", "parity"):
            key = f"{name}_wire_bytes"
            if key in tx:
                metrics[f"loss_{name}_mbit"] = sample_delta(tx[key], t, split, load_end, np) * 8e-6 / (load_end - split)
        for role in ("tx", "rx"):
            metrics[f"loss_{role}_cpu_pct"] = sample_delta(tx[f"{role}_cpu_ns"], t, load_end - window, load_end, np) / (window * NS) * 100
        metrics["loss_peak_1s_mbit"] = float(max(good_roll[roll_t >= split + 1]))
        for key in ("retries_sent", "rto", "gap_losses", "rs_tx_data", "rs_tx_parity", "rs_tx_partial"):
            metrics[key] = round(sample_delta(tx[key], t, split, load_end, np))
        for key in ("rs_restored", "rs_expired", "rs_evicted", "rs_decode_failed"):
            metrics[key] = round(sample_delta(rx[key], rt, split, load_end, np))
        k = tx["rs_k"][(t >= split) & (t <= load_end)]
        r = tx["rs_r"][(t >= split) & (t <= load_end)]
        metrics["rs_profiles"] = list(dict.fromkeys(f"{a}/{b}" for a, b in zip(k, r)))
        first_rs = t[(t >= split) & (tx["rs_k"] > 0)]
        metrics["rs_first_profile_s"] = float(first_rs[0] - split) if len(first_rs) else None
        for phase, phase_events in [("clean", [e for e in events if e[3] <= split]),
                                    ("loss", [e for e in events if e[2] >= split])]:
            for name in ("app", "retry", "rs", "original"):
                lengths = [e[4] for e in phase_events if e[0] == name or e[1] == name]
                metrics[f"{phase}_{name}_pauses"] = len(lengths)
                metrics[f"{phase}_{name}_p95_ms"] = float(np.percentile(lengths, 95)) if lengths else None
                metrics[f"{phase}_{name}_max_ms"] = max(lengths, default=None)
        for direction in ("fwd", "rev"):
            metrics[f"loss_{direction}_percent"] = info["loss"][direction]["percent"]
        for cause in ("retry", "rs", "original"):
            lengths = [e[4] for e in all_events if e[2] >= split and e[1] == cause]
            metrics[f"loss_all_{cause}_holes"] = len(lengths)
            metrics[f"loss_all_{cause}_p95_ms"] = float(np.percentile(lengths, 95)) if lengths else None
        if "rto_logical_acked" in tx:
            tx_loss = (t >= split) & (t <= load_end)
            rx_loss = (rt >= split) & (rt <= load_end)
            for key in ("peer_window_blocks", "rto_logical_acked", "rto_logical_acked_bytes",
                        "rto_rx_seen", "rto_rx_seen_pending", "rto_rx_unknown"):
                metrics[key] = round(sample_delta(tx[key], t, split, load_end, np))
            metrics["rx_window_drops"] = round(sample_delta(rx["rx_window_drops"], rt, split, load_end, np))
            metrics["rx_span_peak"] = int(max(rx["rx_span_peak"][rx_loss]))
            metrics["recv_q_peak"] = int(max(rx["recv_q"][rx_loss]))
            metrics["tx_peer_span_peak"] = int(max(tx["tx_peer_span"][tx_loss]))
            metrics["app_peak"] = int(max(tx["app_outstanding_messages"][tx_loss]))
            metrics["app_cap_samples"] = int(sum(tx["app_outstanding_messages"][tx_loss] == metrics["app_window"]))
            metrics["loss_cwnd_mib"] = float(np.median(tx["cwnd_bytes"][tx_loss]) / 2**20)
            metrics["loss_min_cwnd_mib"] = float(min(tx["cwnd_bytes"][tx_loss]) / 2**20)
    extra = (tx, rx, t, rt, roll_t, tx_roll, good_roll, events, split, info)
    return metrics, extra


def plot_trial(directory, metrics, series, np, plt):
    tx, rx, t, rt, roll_t, tx_roll, good_roll, events, split, info = series
    has_repeat = "ack_repeat_acks" in tx
    fig, panels = plt.subplots(8 if has_repeat else 7, 1, figsize=(13, 18 if has_repeat else 16), sharex=True, constrained_layout=True)
    title = {"unlimited": "Без шейпера · cwnd 1 МиБ", "line-20": "Шейпер 20 Мбит/с в каждую сторону · cwnd 1 МиБ",
             "window-8": "Без шейпера · cwnd 8 МиБ", "zero": "Контроль без задержки"}[info["profile"]]
    fig.suptitle(f"ETCP · RTT {2 * info['one_way_ms']} мс · {title} ({metrics['trial']})", fontsize=16)

    def label(ax, name):
        ax.set_ylabel(name)
        if ax.get_legend_handles_labels()[1]:
            ax.legend(loc="upper left", ncol=4, fontsize=8)

    ax = panels[0]
    ax.plot(roll_t, tx_roll, label="Линия Ethernet TX, окно 1 с", color="tab:blue")
    ax.plot(roll_t, good_roll, label="Goodput RX, окно 1 с", color="tab:green")
    ax.plot(t, tx["pacing_Bps"] * 8e-6, label="Pacing", lw=1, color="tab:orange")
    ax.plot(t, tx["bbr_bw_q16"] * (8 / 65536), label="Оценка BBR", lw=1, color="tab:purple")
    if info["rate_mbit"]:
        ax.axhline(info["rate_mbit"], linestyle=":", color="0.35", label="Лимит netem")
    label(ax, "Скорость, Мбит/с")

    ax = panels[1]
    for key, name, color in [("inflight_bytes", "Inflight", "tab:blue"), ("cwnd_bytes", "Cwnd", "tab:orange"),
                             ("max_cwnd_bytes", "Лимит конфига", "0.55")]:
        ax.plot(t, tx[key] / 2**20, label=name, color=color)
    label(ax, "Окно, МиБ")

    ax = panels[2]
    for key, name in [("tx_cpu_ns", "Отправитель"), ("rx_cpu_ns", "Приёмник")]:
        ax.plot(t[1:], np.diff(tx[key]) / np.diff(tx["time_ns"]) * 100, label=name)
    ax.axhline(100, color="0.65", linestyle=":", lw=1)
    label(ax, "CPU, % ядра")

    ax = panels[3]
    phases = {0: ("STARTUP", "#e7aa3b"), 1: ("DRAIN", "#4b8ac6"), 2: ("PROBE_BW", "#92ba6b"), 3: ("PROBE_RTT", "#bb82ac")}
    changes = [0, *(np.flatnonzero(np.diff(tx["bbr_mode"])) + 1), len(t) - 1]
    named = set()
    for start, end in zip(changes, changes[1:]):
        mode = tx["bbr_mode"][start]
        if mode not in phases:
            continue
        name, color = phases[mode]
        ax.axvspan(t[start], t[end], color=color, alpha=0.19, label=name if name not in named else None, lw=0)
        named.add(name)
    for key, name, style in [("data_rtt_us", "SRTT DATA→ACK", "-"), ("min_rtt_us", "BBR min RTT", "--")]:
        ax.plot(t, np.where(tx[key] > 0, tx[key] / 1000, np.nan), style, label=name, lw=1.3)
    label(ax, "RTT, мс")

    ax = panels[4]
    for event, color, name in [("app", "0.65", "Интервал приложения"), ("retry", "#d05b24", "Дыру закрыл повтор"),
                               ("rs", "#13805c", "Дыру закрыл RS"), ("original", "#7d67a7", "Дыру закрыл оригинал")]:
        points = [(e[3], e[4]) for e in events if e[0] == event or e[1] == event]
        if points:
            x, y = zip(*points)
            ax.scatter(x, y, s=12, color=color, alpha=0.75, label=name)
    for key, color, name in [("rto", "#c23149", "RTO"), ("gap_losses", "#2666a3", "GAP loss")]:
        indices = np.flatnonzero(np.diff(tx[key]) > 0) + 1
        if len(indices):
            ax.plot(t[indices], np.full(len(indices), 0.03 if key == "rto" else 0.09), "|", color=color, alpha=0.6,
                    ms=6, transform=ax.get_xaxis_transform(), label=name)
    ax.set_ylim(bottom=0)
    label(ax, f"Паузы ≥{PAUSE_MS} мс")

    ax = panels[5]
    right = ax.twinx()
    k, = ax.step(t, tx["rs_k"], where="post", label="K", color="tab:blue", lw=1.4)
    parity, = right.step(t, tx["rs_r"], where="post", label="R", color="tab:purple", lw=1.4)
    base, = right.step(t, tx["rs_base_r"], where="post", label="Базовый R", color="0.4", lw=1.4)
    ax.set_ylabel("RS, DATA K")
    right.set_ylabel("RS, parity R")
    ax.set_ylim(-1, max(tx["rs_k"]) + 4)
    right.set_ylim(-0.2, max(tx["rs_r"]) + 1)
    ax.legend(handles=[k, parity, base], loc="upper left", ncol=3, fontsize=8)

    ax = panels[6]
    errors = ax.twinx()
    for key, name, color in [("retries_sent", "Отправлено повторов", "tab:orange"),
                             ("rs_tx_partial", "Незавершённые TX-пачки", "tab:brown")]:
        target = ax if key == "retries_sent" else errors
        target.step(t, tx[key] - tx[key][0], where="post", label=name, color=color, lw=1.3)
    for key, name, color in [("rs_restored", "Принято восстановленных DATA", "tab:green"),
                             ("rs_expired", "Истекли RX-пачки", "tab:pink"), ("rs_evicted", "Вытеснены RX-пачки", "tab:purple"),
                             ("rs_decode_failed", "Ошибки задания", "tab:red")]:
        target = ax if key == "rs_restored" else errors
        target.step(rt, rx[key] - rx[key][0], where="post", label=name, color=color, lw=1.3)
    ax.set_ylabel("DATA, накоплено")
    errors.set_ylabel("Пачки RS, накоплено")
    errors.set_ylim(bottom=-0.1)
    ax.legend(handles=ax.get_lines() + errors.get_lines(), loc="upper left", ncol=3, fontsize=8)
    if has_repeat:
        ax = panels[7]
        ax.step(t, tx["ack_repeat_acks"], where="post", label="Попыток подтверждено повтором", color="tab:green")
        ax.step(rt, rx["ack_repeat_sections"], where="post", label="Секций ACK_REPEAT отправлено", color="tab:blue")
        label(ax, "Повторы ACK, накоплено")
    ax.set_xlabel("Секунды от первого DATA")
    ax.set_xlim(0, info["clean_seconds"] + info["loss_seconds"])
    for ax in panels:
        if info["loss_seconds"]:
            ax.axvline(split, color="#b76a31", lw=1, linestyle="--")
        ax.grid(axis="y", alpha=0.18)
    if info["loss_seconds"]:
        panels[0].text(split + 0.35, 0.96, "2% UDP · серии 1–4", transform=panels[0].get_xaxis_transform(),
                       va="top", fontsize=9, color="#a05424")
    fig.savefig(directory, dpi=140)
    plt.close(fig)


def interval(rows, key, digits=2):
    values = [r[key] for r in rows if r.get(key) is not None]
    if not values:
        return "—"
    middle = f"{statistics.median(values):.{digits}f}"
    return middle if len(values) == 1 else f"{middle} ({min(values):.{digits}f}–{max(values):.{digits}f})"


def write_report(directory, indexed):
    grouped = {p: [r for r, _ in indexed if r["profile"] == p] for p in PROFILES}
    names = {"unlimited": "Без шейпера, 1 МиБ", "line-20": "20 Мбит/с, 1 МиБ", "window-8": "Без шейпера, 8 МиБ"}
    lines = ["# ETCP на 150 + 150 мс", "", "Числа ниже — медиана и диапазон отдельных прогонов.",
             "Скорость — доставленные в порядке байты приложения, среднее за последние 10 секунд фазы.", "",
             "| Профиль | Прогоны | Выход из STARTUP, с | До 90%, с | Пик 1 с, Мбит/с | Чистый goodput, Мбит/с | С потерями, Мбит/с |",
             "|---|---:|---:|---:|---:|---:|---:|"]
    for profile, rows in grouped.items():
        if not rows:
            continue
        fields = ("startup_exit_s", "time_to_90_s", "clean_peak_1s_mbit", "clean_mbit", "loss_mbit")
        lines.append(f"| [{names[profile]}]({profile}.png) | {len(rows)} | " + " | ".join(interval(rows, k) for k in fields) + " |")
    lines += ["", "## Паузы и Reed–Solomon", "",
              "Учитываются паузы от 20 мс. Пауза упорядочивания начинается, когда уже есть последующие DATA, "
              "но отсутствует первый нужный фрагмент. Тип закрытия подтверждён принятым DATA и номером попытки "
              "или путём доставки RS. Интервал между сообщениями приложения измеряется отдельно. "
              "Сводка CSV также содержит число и p95 всех подтверждённых дыр без порога 20 мс.", "",
              "| Профиль | RS K/R (ненулевые) | DATA, принятые через RS | Истекло / вытеснено RX-пачек | Ошибки задания | "
              "p95 паузы от повтора, мс | p95 паузы от RS, мс |",
              "|---|---|---:|---:|---:|---:|---:|"]
    for profile, rows in grouped.items():
        rows = [r for r in rows if "loss_mbit" in r]
        if not rows:
            continue
        combos = list(dict.fromkeys(p for r in rows for p in r["rs_profiles"] if p != "0/0"))
        sums = {k: sum(r[k] for r in rows) for k in ("rs_restored", "rs_expired", "rs_evicted", "rs_decode_failed")}
        lines.append(f"| {names[profile]} | {', '.join(combos) or '—'} | {sums['rs_restored']} | "
                     f"{sums['rs_expired']} / {sums['rs_evicted']} | {sums['rs_decode_failed']} | "
                     f"{interval(rows, 'loss_retry_p95_ms', 1)} | {interval(rows, 'loss_rs_p95_ms', 1)} |")
    lines += ["", "Счётчики RS суммируются по прогонам, p95 — медиана и диапазон p95 отдельных прогонов. "
              "Истечение или вытеснение означает незавершённую RX-пачку, а не ошибку декодера. "
              "Эти события не учитывают поколения, ни один символ которых не дошёл до RX.", "",
              "## Методика", "",
              "- Поток однонаправленный, 1200 байт на сообщение, MTU 1400. Задержка netem независима по направлениям.",
              "- Потери включаются в той же сессии после чистой фазы. В каждом блоке из 500 UDP на каждом направлении "
              "по одной перемешанной пачке длиной 1, 2, 3 и 4 пакета. Последний неполный блок может дать отклонение от 2%.",
              "- TX — байты ETCP на границе пакетного драйвера с заголовками ETCP, но без сетевого обрамления. "
              "RX goodput может кратковременно превышать лимит линии при освобождении накопленных данных.",
              "- 100% CPU соответствует одному логическому ядру. Замер включает все потоки процесса, "
              "но не является полной загрузкой машины.",
              "- [Сводка CSV](summary.csv). Каталог каждого прогона содержит исходные отсчёты, журнал пауз, "
              "профиль потерь, счётчики сетевого пространства и протокол бенчмарка.", ""]
    (directory / "report.md").write_text("\n".join(lines))


def analyze_loss(directory, indexed, np, plt):
    labels = {"fwd": "Потери только DATA →", "rev": "Потери только ← ACK", "both": "Потери в обе стороны"}
    has_repeat = any("ack_repeat_acks" in series[0] for _, series in indexed)
    fig, grid = plt.subplots(5 if has_repeat else 4, 3, figsize=(18, 15 if has_repeat else 12), sharex="col", constrained_layout=True)
    lines = ["# ETCP при RTT 300 мс — раздельные потери", "",
             "Однонаправленный поток, без шейпера. Лимит cwnd 8 МиБ. Источник допускает 65 536 сообщений.",
             "Потери UDP около 2% сериями 1–4, только в указанных направлениях.", "",
             "| Прогон | Чистый goodput | Goodput с потерями | Линия TX с потерями | RTO | DATA уже принят RX | "
             "DATA уже подтверждён TX | Стопы окна пира | Максимум RX |",
             "|---|---:|---:|---:|---:|---:|---:|---:|---:|"]
    for row, _ in indexed:
        lines.append(f"| {row['trial']} | {row['clean_mbit']:.2f} | {row['loss_mbit']:.2f} | {row['loss_wire_mbit']:.2f} | "
                     f"{row['rto']} | {row['rto_rx_seen']} | {row['rto_logical_acked']} | "
                     f"{row['peer_window_blocks']} | {row['rx_span_peak']} |")
    lines += ["", "Скорости в Мбит/с за последние 10 секунд фазы. RTO и стопы считаются за всю фазу с потерями.",
              "Максимум RX — максимальное расстояние принятого фрагмента от собранной границы.",
              "Физический приход до RTO проверяется по точному номеру попытки. Восстановление RS не считается её приходом.",
              "", "[График по направлениям](loss-overview.png) · [Сводка и дополнительные счётчики](summary.csv)", ""]
    fig.suptitle("ETCP · RTT 300 мс · окно 8 МиБ · изолированные направления потерь", fontsize=17)
    for col, direction in enumerate(labels):
        members = sorted((pair for pair in indexed if pair[0]["loss_direction"] == direction),
                         key=lambda x: x[0]["loss_mbit"])
        if not members:
            raise RuntimeError(f"No diagnostic runs for {direction}")
        row, series = members[len(members) // 2]
        tx, rx, t, rt, roll_t, wire, good, _, split, info = series
        if has_repeat:
            plot_trial(directory / f"details-{direction}.png", row, series, np, plt)
        ax = grid[0, col]
        ax.set_title(f"{labels[direction]} ({row['trial']})")
        ax.plot(roll_t, wire, label="Линия Ethernet TX, окно 1 с")
        ax.plot(roll_t, good, label="Goodput RX, окно 1 с")
        ax.plot(t, tx["pacing_Bps"] * 8e-6, lw=0.8, alpha=0.6, label="Pacing")
        ax = grid[1, col]
        for key, name in (("cwnd_bytes", "Cwnd"), ("inflight_bytes", "Физический inflight"), ("unacked_bytes", "Логически не ACK")):
            ax.plot(t, tx[key] / 2**20, label=name, lw=1.2)
        ax = grid[2, col]
        ax.plot(t, tx["tx_peer_span"], label="TX от границы TILL")
        ax.plot(rt, rx["recv_q"], label="RX ждут сборки", lw=1)
        ax.axhline(16384, color="0.5", linestyle=":", label="Лимит RX")
        ax = grid[3, col]
        for vals, name in [(tx["rto"], "Все RTO"), (tx["rto_rx_seen"], "Попытка уже принята RX"),
                           (tx["rto_logical_acked"], "Блок уже подтверждён TX")]:
            ax.step(t, vals - vals[0], where="post", label=name, lw=1.25)
        y_labels = ["Скорость, Мбит/с", "Окно, МиБ", "Фрагменты", "Накоплено RTO"]
        if has_repeat:
            y_labels.append("Повторы ACK, накоплено")
            ax = grid[4, col]
            if "ack_repeat_acks" in tx:
                ax.step(t, tx["ack_repeat_acks"], where="post", label="Попыток подтверждено повтором")
                ax.step(rt, rx["ack_repeat_sections"], where="post", label="Секций отправлено", alpha=0.65)
        for row_idx, label in enumerate(y_labels):
            axis = grid[row_idx, col]
            axis.axvline(split, linestyle="--", color="#895432", lw=1)
            axis.grid(alpha=0.18)
            if axis.get_legend_handles_labels()[1]:
                axis.legend(loc="upper left", fontsize=8)
            if col == 0:
                axis.set_ylabel(label)
        ax.set_xlabel("Секунды от первого DATA")
        ax.set_xlim(0, info["clean_seconds"] + info["loss_seconds"])
    fig.savefig(directory / "loss-overview.png", dpi=125)
    plt.close(fig)
    if has_repeat:
        lines += ["", "Скорость, CPU, BBR, паузы, RS и повторы ACK по направлениям. "
                  "[Только DATA](details-fwd.png) · [Только ACK](details-rev.png) · [В обе стороны](details-both.png)."]
    (directory / "report.md").write_text("\n".join(lines))


def analyze(directory):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    import numpy as np

    indexed = [trial_metrics(run, np) for run in sorted(directory.iterdir()) if (run / "trial.json").exists()]
    if not indexed:
        raise RuntimeError(f"No trials in {directory}")
    rows = [row for row, _ in indexed]
    keys = list(dict.fromkeys(k for row in rows for k in row))
    with (directory / "summary.csv").open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=keys)
        writer.writeheader()
        writer.writerows(rows)
    save_json(directory / "summary.json", rows)
    run_file = directory / "run.json"
    if run_file.exists() and json.loads(run_file.read_text()).get("diagnose_loss"):
        analyze_loss(directory, indexed, np, plt)
        return
    write_report(directory, indexed)
    for profile in PROFILES:
        members = sorted((item for item in indexed if item[0]["profile"] == profile), key=lambda x: x[0]["clean_mbit"])
        if members:
            row, series = members[len(members) // 2]
            plot_trial(directory / f"{profile}.png", row, series, np, plt)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--clean-seconds", type=int, default=30)
    parser.add_argument("--loss-seconds", type=int, default=30)
    parser.add_argument("--smoke", action="store_true")
    parser.add_argument("--diagnose-loss", action="store_true")
    parser.add_argument("--analyze-only", action="store_true")
    parser.add_argument("--loss-direction", choices=("both", "fwd", "rev"), default="both", help=argparse.SUPPRESS)
    parser.add_argument("--app-window", type=int, default=8192, help=argparse.SUPPRESS)
    parser.add_argument("--bench", type=Path, default=BENCH, help=argparse.SUPPRESS)
    parser.add_argument("--trial", nargs=4, help=argparse.SUPPRESS)
    args = parser.parse_args()
    output = args.output.resolve()
    bench = args.bench.resolve()
    try:
        if args.trial:
            profile, clean, loss, seed = args.trial
            trial(output, profile, int(clean), int(loss), int(seed), args.loss_direction, args.app_window, bench)
        else:
            if not args.analyze_only:
                if args.clean_seconds < 20 or args.loss_seconds < 10:
                    parser.error("Use at least 20 clean seconds and 10 loss seconds")
                if args.smoke and args.diagnose_loss:
                    parser.error("--smoke and --diagnose-loss are mutually exclusive")
                run_series(output, args.clean_seconds, args.loss_seconds, args.smoke, args.diagnose_loss, bench)
            analyze(output)
    except (OSError, RuntimeError, subprocess.SubprocessError) as exc:
        parser.exit(1, f"ERROR {exc}\n")


if __name__ == "__main__":
    main()
