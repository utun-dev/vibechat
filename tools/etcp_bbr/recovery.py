"""Воспроизведение пауз в одном соединении bench_etcp_adaptive и сверка подтверждений."""
import argparse
import csv
from dataclasses import replace
from itertools import groupby
import os
from pathlib import Path
import subprocess

from requirements import CASES, Link, TESTS, reserve_bench
from requirements_report import percentile, write_csv


# Значения поля outage в стенде test_etcp_multipath.c.
FAULTS = ("run", "hold", "drop", "ack-loss", "first", "middle", "last", "single")
PROFILES = ("fast", "slow", "single", "3.1", "3.2")


def stages(profile):
    """Мобильный профиль сохраняет соединение и накопленную историю между паузами."""
    base = CASES["8.5"].link
    if profile == "single":
        yield 0, 2500, Link(30, 10000, outage=FAULTS.index("single"))
    elif profile in ("3.1", "3.2"):
        yield 0, 5000, CASES[profile].link
    else:
        yield 1, 5000, base
        for fault in ("hold", "drop", "hold", "ack-loss", "first", "middle", "last"):
            yield 2, 500, replace(base, outage=FAULTS.index(fault))
            if profile == "slow":
                yield 4, 5000, replace(base, rate=200)
            yield 3, 6000, base


def measure(folder, profile, seed):
    folder.mkdir()
    plan = list(stages(profile))
    split = CASES[profile].split if profile in CASES else 0
    with (folder/"plan.txt").open("w") as out:
        print(len(plan), 0, 0, split, 0, 0, 0, 4, int(profile == "single"), 2048, file=out)
        for phase, ms, config in plan:
            print(phase, ms, *config.params(), file=out)
    env = {k:v for k,v in os.environ.items() if not k.startswith(("UTUN_MULTIPATH_", "UTUN_TEST_"))}
    env.update(UTUN_MULTIPATH_SCHEDULE=str(folder/"plan.txt"), UTUN_MULTIPATH_DIAG=str(folder/"data.csv"),
               UTUN_MULTIPATH_DELIVERY=str(folder/"delivery.csv"), UTUN_MULTIPATH_DIAG_MS="25",
               UTUN_MULTIPATH_RECOVERY=str(folder/"recovery.csv"))
    with (folder/"run.log").open("w") as log:
        proc = subprocess.run(["./bench_etcp_adaptive", "internet", "recovery-"+profile, str(seed), "0", "0"],
                              cwd=TESTS, env=env, stdout=log, stderr=subprocess.STDOUT)
    if proc.returncode:
        raise RuntimeError(f"{folder}/run.log — стенд завершился с кодом {proc.returncode}")


def check(condition, message):
    if not condition:
        raise ValueError(message)


class Sender:
    """Разбор событий одного направления. Все ключи попыток включают seq и номер отправки."""

    def __init__(self, till, count):
        self.till, self.count = till, count
        self.tx = {}          # attempt -> (время, link_serial вместе с поколением)
        self.original = {}    # seq -> первая принятая транспортом попытка
        self.pending = {}     # ещё не подтверждённые seq
        self.acked = {}       # только точные физические ACK
        self.rto = {}         # тайм-аут, пока логическая DATA ещё нужна
        self.repaired = set()
        self.retry_ack = {}   # первое точное подтверждение повторной попытки для seq
        self.sacked = set()   # уже доставлены, но пока выше границы ACK_TILL
        self.windows = {}     # end_serial -> (время получения, маска)
        self.last_report = {}  # последний номер окна в каждом поколении пути
        self.width = 0
        self.opened = {}      # seq -> первое наблюдение обгона
        self.closed = {}      # seq -> длительность обгона до подтверждения оригинала
        self.retries = {}
        self.earlier = {}     # seq -> срок, приближённый по незакрытой дыре
        self.groups = 0
        self.samples = 0
        self.repeat_ack = 0

    def send(self, now, attempt, serial):
        seq = attempt >> 16
        check(attempt not in self.tx and serial, f"Двойная отправка попытки {attempt}")
        self.tx[attempt] = now, serial
        if seq in self.original:
            self.retries.setdefault(seq, now)
        else:
            self.original[seq] = self.pending[seq] = attempt

    def group(self, now, serial, till, count, entries, released, sample):
        """Применить одну датаграмму. Только потом проверять, остались ли обогнанные оригиналы."""
        epoch = serial >> 32
        check(till >= self.till, f"ACK_TILL откатился {self.till} → {till}")
        confirmed = set(released)
        self.repeat_ack += len(confirmed.difference(i >> 16 for i, _ in entries))
        confirmed.update(range(self.till+1, till+1))
        highest = 0
        sample_seen = False
        for attempt, recovered in entries:
            seq = attempt >> 16
            if attempt not in self.tx:
                # Служебная отправка при установке соединения могла предшествовать открытию журнала.
                check(seq not in self.original, f"Нет TX для ACK {attempt}")
                continue
            number = self.tx[attempt][1]
            if number >> 32 != epoch:
                continue
            if recovered:
                self.repaired.add(seq)
                continue
            if attempt in self.acked:
                continue
            self.acked[attempt] = now
            sample_seen |= attempt == sample
            if self.original[seq] != attempt:
                self.retry_ack.setdefault(seq, now)
            if self.pending.get(seq) == attempt and seq in confirmed:
                highest = max(highest, number)
                if seq in self.opened and seq not in self.retries:
                    self.closed[seq] = now-self.opened[seq]
        if sample and sample in self.tx:
            check(self.original[sample >> 16] == sample and sample_seen and sample not in self.rto,
                  f"Недостоверная точка скорости по попытке {sample}")
            self.samples += 1
        for seq in confirmed:
            self.pending.pop(seq, None)
        if highest:
            for seq, attempt in self.pending.items():
                number = self.tx[attempt][1]
                if number >> 32 == epoch and number < highest:
                    self.opened.setdefault(seq, now)
        # Сверка с реальным счётчиком ETCP. ACK_TILL может перекрывать ранее принятые точные ACK.
        new = sum(seq > self.till and seq not in self.sacked for seq in confirmed)
        check(new == count-self.count, f"Доставлено {count-self.count}, подтверждений {new} при t={now}")
        self.sacked.update(seq for seq in confirmed if seq > till)
        self.sacked.difference_update(range(self.till+1, till+1))
        self.till, self.count = till, count
        self.groups += 1
        return new

    def shorten(self, seq, serial, due):
        """Сверить решение отправителя с исходными DATA, подтверждёнными к концу датаграммы."""
        attempt = self.pending.get(seq)
        check(attempt and self.tx[attempt][1] == serial and seq == self.till+1,
              f"Ускорен повтор чужой или закрытой DATA {seq}, serial={serial}")
        check(seq in self.opened and seq not in self.retries, f"Нет обгона исходной DATA {seq}")
        check(due >= self.opened[seq], f"Срок раньше наблюдения обгона {seq}")
        check(seq not in self.earlier or due <= self.earlier[seq], f"Отложен повтор обогнанной DATA {seq}")
        self.earlier[seq] = due

    def report(self, now, end, mask):
        check(mask and set(mask) <= {"0", "1"} and (end & 0xffffffff) % len(mask) == 0,
              f"Некорректная маска потерь для serial={end}")
        check(self.width in (0, len(mask)), "Изменился размер окна потерь")
        self.width = len(mask)
        check(end > self.last_report.get(end >> 32, 0), f"Повтор окна потерь {end}")
        self.windows[end] = now, mask
        self.last_report[end >> 32] = end

    def history(self, ids):
        """Исход по наблюдениям отправителя. Окно может прийти уже во время следующей паузы."""
        result, marked, ready, reason = "intact", set(), 0, ""
        if not self.windows:
            return "unknown", None, None, "no-report"
        for attempt in ids:
            seq = attempt >> 16
            serial = self.tx[attempt][1]
            bit = ((serial & 0xffffffff)-1) % self.width
            end = serial + self.width-1-bit
            if end not in self.windows or end >> 32 != serial >> 32:
                reason = "skipped-window" if self.last_report.get(serial >> 32, 0) > end else "no-report"
                return "unknown", None, None, reason
            at, mask = self.windows[end]
            ready = max(ready, at)
            if mask[bit] == "1":
                marked.add(attempt)
                # Поздний оригинал, восстановление RS и один ACK_TILL не доказывают необходимость повтора.
                if attempt in self.acked or seq in self.repaired or seq not in self.retry_ack:
                    result, reason = "unknown", "ambiguous-attempt"
                elif result != "unknown":
                    result = "retry"
                    ready = max(ready, self.retry_ack[seq])
        return result, marked, ready, reason


def milliseconds(at, start):
    return round((at-start)/1000, 3) if at is not None else None


def check_traffic(episode):
    """Считать все короткие проверки в паузе и датаграммы с ответом, в том числе после разморозки."""
    resume = episode["resume"]
    checks = [(key, size) for t,key,size in episode["checks"] if t < resume]
    later = [(key, size) for t,key,size in episode["checks"] if t >= resume]
    replies = episode["replies"]
    return dict(data_checks=sum(bool(key) for key,_ in checks), requests=sum(not key for key,_ in checks),
                request_bytes=sum(size for key,size in checks if not key), check_bytes=sum(size for _,size in checks),
                requests_after=sum(not key for key,_ in later), check_bytes_after=sum(size for _,size in later),
                requests_rx=sum(count for _,count,_ in replies), replies=len(replies), replies_after=sum(t>=resume for t,_,_ in replies),
                reply_bytes=sum(size for _,_,size in replies))


def pause_ingress(rows):
    """Все байты прямого направления на входе шейпера. Его выход во время полной остановки равен нулю."""
    for phase, group in groupby(rows, key=lambda row: row["phase"]):
        if phase == "changed":
            yield sum(int(row["channel_received_bytes"]) for row in group if row["side"] == "0")


def analyze(file):
    """Входящие DATA используются только для независимой проверки результата в конце опыта."""
    sender = None
    arrivals, first_rx, episodes = {}, {}, []
    entries, released, sample = [], [], 0
    current = None
    finished = False
    with file.open() as stream:
        reader = csv.reader(stream)
        check(next(reader) == ["us", "event", "id", "serial", "value"], f"Формат событий {file}")
        for t, kind, key, number, value in reader:
            now, key, number = int(t), int(key), int(number)
            if kind == "start":
                check(sender is None, "Повторный старт")
                sender = Sender(key, int(value))
                continue
            check(sender is not None and not finished, f"Событие за границей опыта {kind}")
            if kind == "tx":
                sender.send(now, key, number)
            elif kind == "rx":
                arrivals.setdefault(key, now)
                first_rx.setdefault(key >> 16, key)
            elif kind == "drop":
                current["drop"] = key
                if current["fault"] == "single":
                    current.update(resume=now, end=key >> 16)
            elif kind == "rto":
                if value == "0" and key in sender.tx:
                    sender.rto[key] = now
            elif kind in ("ack", "rs"):
                entries.append((key, kind == "rs"))
            elif kind == "delivered":
                released.append(key)
            elif kind == "sample":
                sample = key
            elif kind == "loss":
                sender.report(now, number, value)
            elif kind == "pause":
                check(not current or "clear" in current, "Очередь предыдущей паузы не подтвердилась")
                current = dict(fault=FAULTS[int(value)], start=now, low=key, checks=[], replies=[])
                episodes.append(current)
            elif kind == "check":
                check(now >= number, f"Досрочная проверка в {now}, срок {number}")
                check(not key or key in sender.tx, f"Проверка без отправки DATA {key}")
                if current:
                    current["checks"].append((now, key, int(value)))
            elif kind == "reply":
                if current:
                    current["replies"].append((now, key, int(value)))
            elif kind == "earlier":
                sender.shorten(key, number, int(value))
            elif kind == "resume":
                check(current["fault"] == FAULTS[int(value)], "Не совпали начало и конец паузы")
                current.update(resume=now, end=number)
            elif kind == "feedback":
                new = sender.group(now, number, key, int(value), entries, released, sample)
                if current and "resume" in current:
                    current.setdefault("answer", now)
                    if new:
                        current.setdefault("progress", now)
                    if sample in sender.tx and sender.tx[sample][0] >= current["resume"]:
                        current.setdefault("fresh", now)
                    if key >= current["end"]:
                        current.setdefault("clear", now)
                entries, released, sample = [], [], 0
            elif kind == "finish":
                check(not entries and not released and not sample, "Незавершённая датаграмма ACK")
                check(sender.count == int(value) and sender.till == key, "Счётчики после последней группы изменились")
                check(not sender.pending, f"Остались неподтверждённые DATA {list(sender.pending)[:5]}")
                finished = True
            else:
                raise ValueError(f"{file}:{reader.line_num} — неизвестное событие {kind}")
    check(finished, f"Нет конца опыта в {file}")
    check(all(seq in first_rx for seq in sender.original), "Подтверждена отсутствующая на RX DATA")
    summary = dict(groups=sender.groups, samples=sender.samples, originals=len(sender.original), repeat_ack=sender.repeat_ack,
                   earlier=len(sender.earlier),
                   holes=len(sender.opened), closed_without_retry=len(sender.closed),
                   p95_reorder_ms=percentile(sender.closed.values(), 95)/1000 if sender.closed else None,
                   max_reorder_ms=max(sender.closed.values(), default=0)/1000,
                   timeouts=len(sender.rto), arrived_after_rto=sum(arrivals.get(i, 0) > t for i,t in sender.rto.items()))
    results = [episode_result(sender, e, arrivals, first_rx) for e in episodes]
    pauses = [row for row in results if row["fault"] != "single"]
    if pauses:
        with file.with_name("data.csv").open() as stream:
            ingress = list(pause_ingress(csv.DictReader(stream)))
        check(len(ingress) == len(pauses), f"{file} — расходятся фазы шейпера и паузы")
        for row, size in zip(pauses, ingress):
            row["pause_bytes"] = size
    return summary, results


def episode_result(sender, episode, arrivals, first_rx):
    fault = episode["fault"]
    check("progress" in episode and "clear" in episode, f"{fault} — не подтверждена старая очередь")
    resume, clear = episode["resume"], episode["clear"]
    ids = [sender.original[seq] for seq in range(episode["low"]+1, episode["end"]+1)]
    check(bool(ids), f"{fault} — пустая серия")
    history, marked, ready, reason = sender.history(ids)
    missing = {i for i in ids if i not in arrivals}
    if fault in ("first", "middle", "last", "single"):
        check(missing == {episode.get("drop")}, f"{fault} — неверная точечная потеря {missing}")
    if fault in ("hold", "ack-loss"):
        check(not missing, f"{fault} — потеря оригиналов {missing}")
    if fault == "drop":
        check(bool(missing), "Обрыв не затронул исходные DATA")
    retry_first = {i for i in ids if first_rx[i >> 16] != i}
    # Ответ на запрос может продвинуть ACK_TILL за счёт данных, которые дошли ещё до обрыва.
    # Время закрытия первой реальной дыры берём по приходу копии на приёмнике.
    first_repair = arrivals[first_rx[min(missing) >> 16]] if missing else None
    if history != "unknown":
        check(marked == missing == retry_first, f"{fault} — расходятся маски и RX {marked}/{missing}/{retry_first}")
    timed = [i for i in ids if i in sender.rto]
    holes = [i >> 16 for i in ids if i >> 16 in sender.opened]
    waits = [sender.retries[s]-sender.opened[s] for s in holes if sender.retries.get(s, 0) >= sender.opened[s]]
    deadlines = [sender.earlier[s]-sender.opened[s] for s in holes if s in sender.earlier]
    retries = [t for i,(t,_) in sender.tx.items() if sender.original[i >> 16] != i and episode["start"] <= t <= clear]
    return dict(fault=fault, originals=len(ids), timeouts=len(timed), late_rx=sum(arrivals.get(i, 0)>sender.rto[i] for i in timed),
                late_ack=sum(sender.acked.get(i, 0)>sender.rto[i] for i in timed), holes=len(holes),
                max_hole_to_retry_ms=max(waits)/1000 if waits else None, earlier=len(deadlines),
                max_hole_to_due_ms=max(deadlines)/1000 if deadlines else None, pause_retries=sum(t<resume for t in retries),
                retries_after_progress=sum(t>=episode["progress"] for t in retries),
                first_answer_ms=milliseconds(episode["answer"], resume), progress_ms=milliseconds(episode["progress"], resume),
                first_repair_ms=milliseconds(first_repair, resume),
                fresh_ms=milliseconds(episode.get("fresh"), resume), clear_ms=milliseconds(clear, resume), history=history, unknown_reason=reason,
                history_ms=milliseconds(ready, resume), missing=len(missing), marked=len(marked) if marked is not None else None,
                retry_first=len(retry_first), **check_traffic(episode))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("--profiles", nargs="+", choices=PROFILES, default=PROFILES)
    parser.add_argument("--repeat", type=int, default=1)
    parser.add_argument("--read", action="store_true", help="Пересчитать результаты уже записанной серии")
    args = parser.parse_args()
    if args.repeat < 1:
        parser.error("Нужен хотя бы один повтор")
    root = args.folder.resolve()
    rows, totals = [], []
    with reserve_bench():
        if not args.read:
            root.mkdir(parents=True, exist_ok=False)
        for seed in range(1, args.repeat+1):
            for name in args.profiles:
                folder = root/f"{name}-{seed}"
                if not args.read:
                    measure(folder, name, seed)
                summary, pauses = analyze(folder/"recovery.csv")
                totals.append(dict(profile=name, seed=seed, **summary))
                rows.extend(dict(profile=name, seed=seed, episode=i, **r) for i,r in enumerate(pauses, 1))
                print(folder.name, summary, flush=True)
    write_csv(root/"summary.csv", totals)
    write_csv(root/"pauses.csv", rows)


if __name__ == "__main__":
    main()
