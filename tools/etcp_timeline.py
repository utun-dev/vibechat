#!/usr/bin/env python3
"""Срезы BBR/ETCP через control socket. Один CSV-ряд на путь за фактический интервал."""
import argparse
import csv
import socket
import struct
import sys
import time
from pathlib import Path

FRAME = struct.Struct("=HBB")
HEADER = struct.Struct("=3Q3I")
LINK = struct.Struct("=20Q19I16s24s32s32s")
PEER = struct.Struct("=Q32s")
COUNTERS = "wire_tx_bytes wire_rx_bytes data_tx_bytes data_rx_bytes acked_bytes retries loss_rto loss_gap loss_rs window_blocks pacing_blocks io_blocks selector_eligible selector_chosen".split()
STATES = "epoch path up io_ready pacer_wait flight_bytes flight_packets cwnd_bytes model_cwnd_bytes pacing_Bps srtt_us min_rtt_us rto_us safe_Bps safe_cwnd rx_ref_us rx_extra_us rx_jitter_us rx_marks".split()
FIELDS = ("time_us dt_us peer connection generation path epoch phase event event_count last_event_us last_rtt_age_us forward_rate_reason wait_reason wait_value wait_threshold "
          "flight_bytes cwnd_bytes model_cwnd_bytes queued_bytes unacked_bytes budget_bytes head_bytes "
          "data_tx_kbps data_rx_kbps acked_kbps").split() + COUNTERS + [s for s in STATES if s not in
          ("epoch", "path", "flight_bytes", "cwnd_bytes", "model_cwnd_bytes")]


def read_exact(sock, size):
    parts = bytearray()
    while len(parts) < size:
        chunk = sock.recv(size - len(parts))
        if not chunk:
            raise ConnectionError("control socket закрыл соединение")
        parts.extend(chunk)
    return parts


def request(sock, command, seq):
    sock.sendall(FRAME.pack(FRAME.size, command, seq))
    size, kind, reply_seq = FRAME.unpack(read_exact(sock, FRAME.size))
    if not FRAME.size <= size <= 32768 or reply_seq != seq:
        raise ValueError(f"неверный ответ control socket size={size} seq={reply_seq}, ожидали {seq}")
    data = read_exact(sock, size - FRAME.size)
    if kind == 0xff:
        raise ValueError(data[1:].rstrip(b"\0").decode(errors="replace") or "ошибка control socket")
    if kind != (command | 0x80):
        raise ValueError(f"неверный тип ответа {kind:#x}")
    return data


def peers(sock):
    data = request(sock, 1, 1)
    if not data or len(data) != 1 + data[0] * PEER.size:
        raise ValueError("повреждён список подключений")
    return [(peer, name.split(b"\0", 1)[0].decode(errors="replace")) for peer, name in PEER.iter_unpack(data[1:]) if peer]


def samples(data):
    if len(data) < HEADER.size or (len(data) - HEADER.size) % LINK.size:
        raise ValueError("неверный размер среза ETCP")
    now, conn, queued, unacked, budget, head = HEADER.unpack_from(data)
    paths = {}
    for generation, *values in LINK.iter_unpack(memoryview(data)[HEADER.size:]):
        if generation in paths:
            raise ValueError(f"повтор поколения пути {generation}")
        n = len(COUNTERS)
        counts = dict(zip(COUNTERS, values[:n]))
        event_seq, event_at, last_rtt, wait_value, wait_threshold = values[n:n+5]
        row = dict(zip(STATES, values[n+5:-4]))
        phase, event, wait, rate_reason = (s.split(b"\0", 1)[0].decode("ascii") for s in values[-4:])
        row.update(phase=phase, event=event, wait_reason=wait, forward_rate_reason=rate_reason, wait_value=wait_value, wait_threshold=wait_threshold, last_rtt_age_us=now-last_rtt if last_rtt else "", queued_bytes=queued,
                   unacked_bytes=unacked, budget_bytes=budget, head_bytes=head)
        paths[generation] = (counts, row, event_seq, event_at)
    return now, conn, paths


def capture(sock, peer, writer, seconds, period):
    sock.sendall(FRAME.pack(FRAME.size + 8, 2, 2) + struct.pack("=Q", peer))
    start = deadline = time.monotonic()
    origin = None
    previous = {}
    seq = 2
    count = 0
    while deadline <= start + seconds:
        time.sleep(max(0, deadline - time.monotonic()))
        seq = seq % 255 + 1
        now, conn, paths = samples(request(sock, 10, seq))
        if origin is None:
            origin = now
        current = {}
        for generation, (counts, row, event_seq, event_at) in paths.items():
            key = (conn, generation, row["epoch"])
            current[key] = (now, counts, event_seq)
            if key not in previous:  # Первое наблюдение не является интервалом.
                continue
            then, old_counts, old_seq = previous[key]
            dt = now - then
            delta = {k: counts[k] - old_counts[k] for k in COUNTERS}
            if dt <= 0 or event_seq < old_seq or min(delta.values()) < 0:
                raise ValueError(f"нарушена монотонность среза, путь {key}")
            row.update(delta, time_us=now-origin, dt_us=dt, peer=f"{peer:016x}", connection=f"{conn:016x}",
                       generation=generation, event_count=event_seq-old_seq, last_event_us=event_at-origin if event_at else "")
            if not row["event_count"]:
                row["event"] = ""
            for name in ("data_tx", "data_rx", "acked"):
                row[name+"_kbps"] = round(delta[name+"_bytes"] * 8000 / dt, 2)
            writer.writerow(row)
            count += 1
        previous = current
        # Просроченный опрос пропускаем. Дельты по двум действительным снимкам включают весь пропуск.
        deadline += period
        elapsed = time.monotonic() - deadline
        if elapsed >= 0:
            deadline += (int(elapsed / period) + 1) * period
    return count


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=9091)
    parser.add_argument("--peer", type=lambda s: int(s, 16), help="hex node ID; при одном пире выбирается автоматически")
    parser.add_argument("--list", action="store_true", help="показать ID подключённых пиров")
    parser.add_argument("--seconds", type=int, default=10)
    parser.add_argument("--interval-ms", type=int, default=10)
    parser.add_argument("--csv", type=Path, help="новый CSV-файл; по умолчанию вывод в stdout")
    args = parser.parse_args()
    if args.seconds < 1 or args.interval_ms < 1 or args.interval_ms > 1000 or not 1 <= args.port <= 65535:
        parser.error("нужны положительная длительность, интервал 1..1000 мс и порт 1..65535")
    try:
        with socket.create_connection((args.host, args.port), timeout=5) as sock:
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            available = peers(sock)
            if args.list:
                for peer, name in available:
                    print(f"{peer:016x}  {name}")
                return
            peer = args.peer
            if peer is None and len(available) == 1:
                peer = available[0][0]
            if peer not in {p for p, _ in available}:
                parser.error("выберите подключённый --peer из --list")
            output = args.csv.open("x", encoding="utf-8", newline="") if args.csv else sys.stdout
            try:
                writer = csv.DictWriter(output, fieldnames=FIELDS, lineterminator="\n")
                writer.writeheader()
                count = capture(sock, peer, writer, args.seconds, args.interval_ms / 1000)
                if not count:
                    raise ValueError("нет двух последовательных срезов одного пути")
                print(f"{count} срезов для {peer:016x}", file=sys.stderr)
            finally:
                if args.csv:
                    output.close()
    except (OSError, ValueError) as error:
        parser.exit(1, f"Ошибка сбора ETCP: {error}\n")


if __name__ == "__main__":
    main()
