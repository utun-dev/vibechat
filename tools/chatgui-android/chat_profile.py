#!/usr/bin/env python3
"""Разбор CHATPROF одного процесса, одна сессия JOIN или возобновление после старта.

В tools/chatgui-android выполнить ./gradlew -PchatProfile=true :app:assembleRelease
и установить диагностическую сборку. Включить info для chat_sync, media и sys.
До JOIN запустить adb logcat --pid=PID -v threadtime utun-bridge:I utun-gui:I '*:S' >run.log
Затем python3 chat_profile.py run.log --csv transfers.csv
Время в секундах от JOIN или первого принятого запроса, пустое поле означает отсутствие события.
wait_s отсчитывается от заявки до BLOCK_REQ, first_byte_s от BLOCK_REQ до первого CHUNK.
manual_wait_s отсчитывается от повышения приоритета до следующего BLOCK_REQ.
sources считает все разные источники файла, extra показывает число запусков поверх фонового блока.
chunks и writes считают принятые пакеты и записи на диск раздельно, io_us суммирует время записи.
"""
import argparse
import csv
from collections import Counter
from pathlib import Path


def events(path):
    # Один и тот же лог C может прийти и через JNI, и через системный logcat.
    entries = {}
    with path.open(encoding="utf-8", errors="replace") as stream:
        for line in stream:
            _, marker, payload = line.partition("CHATPROF t=")
            if not marker:
                continue
            fields = payload.split()
            if len(fields) < 2 or not fields[0].isdigit():
                raise ValueError(f"Повреждённая запись CHATPROF в {path}")
            data = dict(item.split("=", 1) for item in fields[2:] if "=" in item)
            entries[payload.strip()] = (int(fields[0]), fields[1], data)
    records = sorted(entries.values(), key=lambda row: row[0])
    if not records:
        raise ValueError(f"В {path} нет CHATPROF. Проверьте сборку и уровни лога.")
    joins = [t for t, name, _ in records if name == "join"]
    if len(joins) > 1:
        raise ValueError("В логе несколько JOIN. Разделите запись на прогоны.")
    start = next((t for t, name, d in records if name == "request" and d.get("gate") == "0"), records[0][0])
    zero = joins[0] if joins else start
    return [((t - zero) / 1e6, name, d) for t, name, d in records if t >= zero]


def transfers(records):
    rows = []
    current = {}
    peers = {}
    for t, name, fields in records:
        uid = fields.get("id")
        if not uid or name == "skip":
            continue
        if name == "request" and fields["gate"] != "0":
            continue
        if name in ("request", "network") and (uid not in current or "finish_s" in current[uid]):
            current[uid] = dict(id=uid, bytes=int(fields["bytes"]), failovers=0, busy=0, chunks=0, io_us=0, extra=0)
            peers[uid] = set()
            rows.append(current[uid])
        row = current.get(uid)
        if not row:
            continue
        if name in ("request", "network", "block", "rx", "exhausted", "assemble", "hash", "hashed", "indexed", "finish", "published"):
            row.setdefault(name + "_s", t)
        if name == "network":
            row.update(blocks=int(fields["blocks"]), cached=int(fields["cached"]))
        elif name == "selected":
            row["extra"] += fields.get("order", "0") != "0" and fields["active"] == "1"
        elif name == "priority" and int(fields["order"]):
            row.setdefault("manual_s", t)
        elif name == "block":
            peers[uid].add(fields["peer"])
            row["sources"] = len(peers[uid])
            if "manual_s" in row and "manual_wait_s" not in row:
                row["manual_wait_s"] = round(t - row["manual_s"], 6)
        elif name == "rx":
            if "block_s" in row:
                row.setdefault("first_byte_s", round(t - row["block_s"], 6))
            row["chunks"] += int(fields["n"])
            if "writes" in fields:
                row["writes"] = row.get("writes", 0) + int(fields["writes"])
            row["io_us"] += int(fields["io"])
            row["last_rx_s"] = t
        elif name == "failover":
            row["failovers"] += 1
        elif name == "busy":
            row["busy"] += 1
        elif name == "finish":
            row.update(rc=int(fields["rc"]), verified=int(fields["verified"]))
        elif name == "published":
            row["published_rc"] = int(fields["rc"])
    for row in rows:
        if "block_s" in row and "request_s" in row:
            row["wait_s"] = round(row["block_s"] - row["request_s"], 6)
    return rows


def summary(records, rows):
    milestones = {}
    counts = Counter()
    skipped = set()
    for t, name, d in records:
        if name in ("join", "admitted", "join_result", "history", "synced", "scan", "rx"):
            milestones.setdefault(name, t)
        if name == "draw" and int(d["n"]):
            milestones.setdefault("draw", t)
            counts["messages"] = max(counts["messages"], int(d["n"]))
        if name == "skip":
            skipped.add((d["reason"], d.get("id", d.get("mid"))))
        if name == "refresh":
            counts["refresh"] += 1
            counts["stale"] += d["stale"] == "true"
        if name == "media_crypto":
            counts["packets"] += int(d["n"])
            counts["verify_us"] += int(d["verify"])
    print(" ".join(f"{key}={value:.3f}s" for key, value in milestones.items()))
    if counts["refresh"]:
        print(f"Сообщений в отрисованном списке до {counts['messages']}, устарело обновлений {counts['stale']}/{counts['refresh']}")
    if skipped:
        print("Пропуски по причинам", dict(Counter(reason for reason, _ in sorted(skipped))))
    if counts["packets"]:
        print(f"Ed25519 на пакет медиа {counts['verify_us'] / counts['packets']:.1f} мкс")
    chunks = sum(row["chunks"] for row in rows)
    io_us = sum(row["io_us"] for row in rows)
    if chunks:
        print(f"Приём {chunks} пакетов, запись {io_us / 1e6:.3f} с, {io_us / chunks:.1f} мкс на пакет")
    print("ID       МиБ       До BLOCK_REQ, с   До данных, с   Финиш, с    Смены   Результат")
    for row in rows:
        status = row.get("published_rc", row.get("rc", "нет финала"))
        print(f"{row['id'][:8]} {row['bytes']/1048576:7.2f} {row.get('wait_s', '')!s:>16} "
              f"{row.get('first_byte_s', '')!s:>13} {row.get('finish_s', '')!s:>12} {row['failovers']:7}   {status}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("log", type=Path)
    parser.add_argument("--csv", type=Path)
    args = parser.parse_args()
    try:
        records = events(args.log)
        rows = transfers(records)
        summary(records, rows)
        if args.csv:
            if args.csv.resolve() == args.log.resolve():
                parser.error("Нужен отдельный путь для CSV")
            with args.csv.open("w", newline="", encoding="utf-8") as stream:
                columns = ("id bytes request_s network_s blocks cached wait_s block_s rx_s last_rx_s failovers busy "
                           "exhausted_s verified assemble_s hash_s hashed_s indexed_s finish_s rc published_s published_rc "
                           "sources extra manual_s manual_wait_s first_byte_s chunks writes io_us")
                writer = csv.DictWriter(stream, fieldnames=columns.split())
                writer.writeheader()
                writer.writerows(rows)
    except (OSError, KeyError, ValueError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
