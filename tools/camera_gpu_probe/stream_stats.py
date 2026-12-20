#!/usr/bin/env python3
"""Сопоставить трассу Android-кодера с первым успешно отправленным UDP-фрагментом к одному соседу."""
import argparse
import re
from collections import defaultdict
from pathlib import Path


def quantiles(values):
    samples = sorted(values)
    if not samples:
        return "—"
    def percentile(q):
        return samples[round((len(samples) - 1) * q)] / 1000
    return " ".join(f"{percentile(q):.2f}" for q in (0.50, 0.95, 0.99))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--epoch", required=True, help="hex, отдельный запуск издателя")
    parser.add_argument("--peer", required=True, help="hex node ID соседа исходящей UDP-сессии")
    parser.add_argument("--lo", type=int, required=True, help="первый PTS после прогрева, мкс")
    parser.add_argument("--hi", type=int, required=True, help="последний PTS перед остановкой, мкс")
    args = parser.parse_args()
    frames, sent = {}, {}
    samples = defaultdict(list)
    epochs = set()
    for line in args.log.read_text(errors="replace").splitlines():
        # Файл одного запуска источника. Проверка не позволяет смешать относительные PTS разных эпох.
        open_event = re.search(r"publisher opened .*? epoch=([0-9a-f]+)", line)
        if open_event:
            epochs.add(open_event[1])
        frame = re.search(r"encoder to publisher .*? pts=(\d+) surfaceToAvcUs=(\d+) outputToFeedUs=(\d+) encodedAtUs=(\d+).* result=1", line)
        if frame:
            pts, age, feed, encoded = map(int, frame.groups())
            if args.lo <= pts <= args.hi:
                frames[pts] = (age, feed, encoded)
        packet = re.search(r"camera-udp: epoch=(\w+) peer=(\w+) frame=\d+ pts=(\d+) sub=\d+ sendUs=(\d+)", line)
        if packet and packet[1] == args.epoch and packet[2] == args.peer:
            pts, stamp = int(packet[3]), int(packet[4])
            sent[pts] = min(sent.get(pts, stamp), stamp)
    if epochs != {args.epoch} or not frames:
        parser.error(f"ожидалась одна эпоха {args.epoch} с кадрами в заданном интервале, получены {epochs} и {len(frames)} кадров")
    previous = None
    for pts, (age, feed, encoded) in sorted(frames.items()):
        samples["surface PTS → AVC"].append(age)
        samples["AVC → publisher"].append(feed)
        if previous is not None:
            samples["интервал AVC"].append(encoded - previous)
        previous = encoded
        if pts in sent:
            samples["AVC → sendto"].append(sent[pts] - encoded)
            samples["surface PTS → sendto"].append(sent[pts] - encoded + age)
    if not samples["AVC → sendto"]:
        parser.error("нет совпадающих UDP-отправок к выбранному соседу")
    for label, values in samples.items():
        print(f"{label}: n={len(values)}, p50/p95/p99 ms {quantiles(values)}")


if __name__ == "__main__":
    main()
