#!/usr/bin/env python3
"""Сводка этапов JOIN и профиля db_async по журналам media.py на одной машине."""

import argparse
import json
import re
import shutil
import sqlite3
import tempfile
from collections import Counter, defaultdict
from contextlib import closing
from pathlib import Path


def verify_members(directory, count, channel, identities):
    """После остановки клиентов сверяем допущенные ключи с теми, что получили до JOIN."""
    names = {f"n{i:02d}" for i in range(1, count + 1)}
    if not names or len(identities) != count or set(identities.values()) != names:
        raise ValueError(f"Ожидалось {count} разных узлов, получены идентификаторы {identities}")
    if not re.fullmatch("[0-9a-f]{64}", channel):
        raise ValueError(f"Некорректный идентификатор канала {channel!r}")
    sql = (f"SELECT lower(hex(ed25519_pubkey)) FROM peers_{channel} "
           "WHERE record_state=0 AND admitted=1 AND deleted=0 AND identity_verified=1")
    expected = Counter(identities.keys())
    for node in sorted(names):
        source = directory / node / "db" / "chats.db"
        # После SIGKILL актуальные данные могут остаться в WAL. Не изменяем исходные файлы опыта.
        with tempfile.TemporaryDirectory() as tmp:
            copy = Path(tmp) / source.name
            shutil.copyfile(source, copy)
            wal = source.with_name(source.name + "-wal")
            if wal.exists():
                shutil.copyfile(wal, copy.parent / wal.name)
            try:
                with closing(sqlite3.connect(copy)) as db:
                    actual = Counter(key for key, in db.execute(sql))
            except sqlite3.Error as exc:
                raise ValueError(f"{node} ошибка чтения {source} ({exc})") from exc
        if actual != expected:
            missing = [identities[key] for key in (expected - actual)]
            raise ValueError(f"{node} отсутствуют {missing}, лишние ключи {list((actual - expected).elements())}")
    print(f"membership verified nodes={count} keys_per_node={count}", flush=True)


def db_windows(lines, start, end):
    """Границы в микросекундах CLOCK_BOOTTIME относятся ко времени вывода окна."""
    for line in lines:
        if "DB window " not in line:
            continue
        prefix, job = line.split("DB window ", 1)[1].split(" job=", 1)
        stamp = int(prefix.split()[0].split("=")[1])
        if start < stamp <= end:
            name, values = job.rsplit(" n=", 1)
            fields = dict(item.split("=") for item in ("n=" + values).split())
            yield name, {k: int(v) for k, v in fields.items()}


def aggregate(windows):
    costs = defaultdict(Counter)
    for name, row in windows:
        for key in (name, "TOTAL"):
            cost = costs[key]
            for field, value in row.items():
                if field in ("peak", "max_wait_us"):
                    cost[field] = max(cost[field], value)
                else:
                    cost[field] += value
    return costs


def report(directory, nodes, begin, end, verify=False):
    with (directory / "events.jsonl").open() as events:
        stages = {}
        identities = {}
        slow, rejected = 0, 0
        for event in map(json.loads, events):
            if "identities" in event:
                identities = event["identities"]
            if "stage" in event:
                stages[event["stage"]] = event
            if "membership_synced" in stages:
                break
            if event.get("rpc") == "channels":
                slow = max(slow, event["ms"])
            if event.get("rejected") == "channels":
                rejected += 1
    if verify:
        if not (directory / "done.json").is_file():
            raise ValueError("Для сверки состава нужен завершённый опыт")
        verify_members(directory, stages["nodes_ready"]["nodes"], stages["channel_created"]["channel"], identities)
    base = stages["channel_created"]["t"]
    for name in ("joins_submitted", "all_joined", "membership_synced"):
        if name in stages:
            stage = stages[name]
            retries = f" retries={stage['retries']}" if "retries" in stage else ""
            print(f"{name} +{(stage['t'] - base) / 1e6:.3f}s{retries}")
    print(f"channels slowest_ms={slow:g} rejected={rejected}" if slow else f"channels over_500ms=0 rejected={rejected}")

    successes, failures = set(), []

    def observe(node, log):
        for line in log:
            if "JOIN finish " in line:
                row = dict(item.split("=", 1) for item in line.split("JOIN finish ", 1)[1].split())
                if row["result"] == "0":
                    successes.add(node)
                else:
                    failures.append(f"{node} attempt={row['attempt']} phase={row['phase']} result={row['result']}")
            yield line

    def selected():
        for node in nodes or sorted(d.name for d in directory.glob("n[0-9]*") if d.is_dir()):
            folder = directory / node
            for path in (*sorted(folder.glob("utun-before-restart-*.log")), folder / "utun.log"):
                with path.open(errors="replace") as log:
                    yield from db_windows(observe(node, log), base + begin * 1e6, base + end * 1e6)

    costs = aggregate(selected())
    if successes or failures:
        print(f"JOIN finish successful_nodes={len(successes)} failed_attempts={len(failures)}")
        for failure in failures:
            print(failure)
    if not costs:
        print("Нет окон БД в этом интервале. Для записи нужен --profile-joins.")
        return
    print("DB windows (ms)               n   err  peak   avgWait   maxWait     wake     work      cpu   commit     post callback")
    for name, row in sorted(costs.items(), key=lambda item: -item[1]["n"]):
        mean = row["wait_us"] / row["n"] / 1000
        times = ("max_wait", "wake", "work", "cpu", "commit", "post", "callback")
        values = " ".join(f"{row[key + '_us'] / 1000:8.1f}" for key in times)
        print(f"{name:23} {row['n']:7} {row['errors']:5} {row['peak']:5} {mean:9.1f} {values}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="Каталог с events.jsonl и журналами узлов")
    parser.add_argument("nodes", nargs="*", help="Узлы для статистики JOIN finish и БД, например n02 n03. По умолчанию все")
    parser.add_argument("--begin", type=float, default=0, help="Начало интервала БД в секундах от channel_created")
    parser.add_argument("--end", type=float, default=float("inf"), help="Конец интервала БД в секундах от channel_created")
    parser.add_argument("--verify-members", action="store_true", help="Сверить состав по ключам в БД всех остановленных узлов")
    args = parser.parse_args()
    if not args.begin < args.end:
        parser.error("--begin must be less than --end")
    try:
        report(args.directory.resolve(), args.nodes, args.begin, args.end, args.verify_members)
    except (OSError, KeyError, ValueError, IndexError) as exc:
        parser.error(f"Ошибка чтения данных стенда {args.directory} ({exc})")
