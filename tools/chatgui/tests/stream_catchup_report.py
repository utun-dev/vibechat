"""Сбор автономного отчёта. Входные CSV содержат исходные отсчёты, в графиках время относительно старта в мс."""
import csv
import json
from pathlib import Path
from statistics import median, quantiles
import sys


def rows(folder, name):
    with (folder / (name + ".csv")).open() as f:
        for row in csv.DictReader(f):
            yield {k: int(x) if k != "role" else x for k, x in row.items()}


def ms(us):
    return round(us / 1000, 3)


def pcm(frames):
    return round(frames / 48, 3)


def collect(folder):
    meta = json.loads((folder / "plan.json").read_text())
    start = meta["origin_us"]
    duration = meta["duration"]
    end = start + duration * 1000
    tracks = {"a": [], "v": [], "f": [], "net": [], "tx": [], "rx": []}
    scenes = meta["scenes"]
    if not meta.get("counts") or not all("end" in e for e in meta["events"]):
        raise ValueError(f"{folder}: прогон не завершён")
    events = [[ms(e["begin"] - start), ms(e["end"] - start), e["kind"], e["ms"]] for e in meta["events"]]
    if meta["step"]:
        events.append([meta["step"], meta["step"], "step", 30])
        events.sort()
    # Накопительные счётчики принадлежат конкретной сессии микшера. Не начислять выигрыш на reset.
    prev = None
    for s in rows(folder, "audio"):
        if s["at"] >= end:
            break
        if s["at"] >= start and s["pts"] >= 0:
            def delta(key):
                return s[key] - prev[key] if prev and s[key] >= prev[key] else s[key]

            gain = delta("gain")
            slow, dsp = delta("slow"), delta("dsp")
            # При частичной выдаче в кванте могли встретиться несколько методов.
            # Полные дельты сохраняем, на ленте показываем преобладающее событие.
            reserve = s["edge"] - s["pts"]
            mode = (6 if s["refill"] else 5 if s["tail"] else 4 if dsp else
                    (2 if s["before"] < s["window"] else 3) if slow else
                    1 if reserve > s["target"] and not s["history"] else 0)
            rate = round(1000 * (1 + gain / s["media"])) if s["media"] else None
            tracks["a"].append([ms(s["at"]-start), ms(reserve), pcm(s["before"]), ms(s["target"]),
                                pcm(s["history"]), ms(s["at"]-s["pts"]), s["request"], rate, mode,
                                pcm(s["tail"]), pcm(gain), pcm(delta("dropped")), pcm(delta("mirror")),
                                pcm(delta("paul")), pcm(delta("silence")), pcm(dsp), pcm(slow),
                                pcm(s["media"]), pcm(s["window"]), ms(s["interval"])])
        prev = s

    last = -10000
    previous = None
    for s in rows(folder, "video"):
        if s["at"] < start or s["at"] >= end or s["position"] < 0:
            continue
        t = ms(s["at"]-start)
        mode = (5 if s["input"] else 6) if s["waiting"] else (
            0 if s["reserve"] <= s["target"] else 1 if s["tempo"] == 1000 else 4 if s["tempo"] == 1600 else
            2 if s["tempo"] == 1200 else 3)
        if s["kind"] == 1:
            tracks["f"].append([t, ms(s["at"] - s["pts"]), ms(s["offset"]), ms(s["shift"]), s["frame"]])
        # Не прореживать переходы в ожидание, смену режима и показ.
        if not s["kind"] and s["at"] - last < 5000 and previous == mode:
            continue
        tracks["v"].append([t, ms(s["reserve"]), ms(s["at"]-s["position"]), s["queued"],
                            s["tempo"], mode, ms(s["target"]), ms(s["floor_age"])])
        last, previous = s["at"], mode

    # Отделить задержку планировщика от специально удержанных пакетов.
    holds = [e for e in meta["events"] if e["kind"] == "net"]
    errors = [[] for _ in scenes]
    scene = hold = 0
    for p in rows(folder, "network"):
        if p["role"] != "tx" or not start <= p["out_us"] < end:
            continue
        t = ms(p["out_us"] - start)
        due = p["fifo_due_us"]
        while hold < len(holds) and holds[hold]["end"] <= due:
            hold += 1
        # Пакет мог стать готов за несколько мкс до закрытия, пока родитель обслуживал второй интерфейс.
        if hold < len(holds) and holds[hold]["begin"] <= p["out_us"]:
            due += holds[hold]["end"] - max(due, holds[hold]["begin"])
        while scene+1 < len(scenes) and t >= scenes[scene]["end"]:
            scene += 1
        errors[scene].append(ms(p["out_us"]-due))
        d = ms(p["out_us"] - p["in_us"])
        net = tracks["net"]
        if not net or int(t // 10) != int(net[-1][0] // 10):
            net.append([t, d, p["queued"], 1, p["bytes"], d, ms(p["delay_us"])])
        else:
            r = net[-1]
            r[1] = max(d, r[1])
            r[2] = max(r[2], p["queued"])
            r[3] += 1
            r[4] += p["bytes"]
            r[5] = min(r[5], d)
    for line in (folder / "control.log").read_text().splitlines():
        _, key, *args = line.split()
        if key in ("tx", "rx") and start <= int(args[0]) < end:
            tracks[key].append([ms(int(args[0]) - start), *map(int, args[1:])])
    if not all(tracks.values()):
        raise ValueError(f"Нет измерений {list(k for k, v in tracks.items() if not v)}")
    for data in tracks.values():
        data.sort(key=lambda r: r[0])
    # Интервалы без предъявления длиннее 250 мс относятся и к промежуткам между сеансами.
    times = [0] + [r[0] for r in tracks["f"]] + [duration]
    gaps = [[i, j] for i, j in zip(times, times[1:]) if j-i > 250]
    summary = []
    for scene, err in zip(scenes, errors):
        lo, hi = scene["start"], scene["end"]
        a, f, net = ([r for r in tracks[k] if lo <= r[0] < hi] for k in ("a", "f", "net"))
        stats = dict(scene=scene["title"], start_ms=lo, end_ms=hi, video=len(f), quanta=len(a),
                     packets=sum(r[3] for r in net), max_network_ms=max((r[1] for r in net), default=None),
                     emulator_p99_ms=round(quantiles(err, n=100, method="inclusive")[98], 3) if len(err) > 1 else None,
                     emulator_max_ms=max(err, default=None),
                     ignored=sum(r[2] > 0 and not r[3] for r in f),
                     video_shift_ms=round(sum(r[3] for r in f), 2) if f else None,
                     video_age_ms=round(median(r[1] for r in f), 2) if f else None,
                     audio_age_ms=round(median(r[5] for r in a), 2) if a else None)
        for i, k in enumerate(("missing", "gain", "discarded", "mirror", "paul", "silence", "soundtouch", "resample", "media"), 9):
            stats[k + "_ms"] = round(sum(s[i] for s in a), 2) if a else None
        summary.append(stats)
    # Недобор нельзя подменять хорошей статистикой, если между сеансами микшер вообще не вызывался.
    if not any(r[17] for r in tracks["a"]) or not tracks["f"] or any(min(err, default=0) < 0 for err in errors):
        raise ValueError(f"{folder}: нет воспроизведения или пакет вышел до назначенного срока")
    with (folder / "summary.csv").open("w") as out:
        writer = csv.DictWriter(out, fieldnames=summary[0].keys())
        writer.writeheader()
        writer.writerows(summary)
    label = "Без помех" if meta.get("baseline") else "Отдельная ступень" if meta.get("step_only") else "Проверка" if meta["quick"] else {
        "abrupt": "Ступенчатый джиттер", "smooth": "Плавный джиттер", "packet": "Джиттер на пакет"
    }[meta["jitter_mode"]]
    if meta.get("reserve"):
        label = "Паузы и восстановление"
    if meta.get("backlog"):
        label = "Догон после паузы PCM"
    hist = []
    if (folder / "reserve.csv").exists():
        for r in rows(folder, "reserve"):
            if not start <= r["at"] < end:
                continue
            bins = [[ms(r[f"{track}{i}"]) for i in range(31)] for track in ("avAV" if "A0" in r else "av")]
            if any(row[-1] < 0 or any(a < b for a, b in zip(row, row[1:])) for row in bins):
                raise ValueError(f"{folder}: нарушена монотонность времени разрывов при {r['at']}")
            hist.append([ms(r["at"] - start), ms(r["audio_hold"]), ms(r["video_hold"]), *bins])
        if not hist:
            raise ValueError(f"{folder}: нет срезов гистограммы")
    if meta.get("reserve"):
        label += " · " + ("с защитой" if hist else "исходный плеер")
    print(folder.name, len(tracks["f"]), "frames,", len(tracks["a"]), "quanta, gaps >250ms", gaps)
    return dict(**tracks, hist=hist, reserve=meta.get("reserve", False), backlog=meta.get("backlog", False),
                duration=duration, scenes=scenes, events=events, gaps=gaps, summary=summary,
                seed=meta["seed"], step=meta["step"], label=label, mode=meta["jitter_mode"],
                stepOnly=meta["step_only"], baseline=meta.get("baseline", False), quick=meta["quick"])


def report(dirs):
    template = Path(__file__).with_name("stream_catchup.html").read_text()
    runs = [collect(folder) for folder in dirs]
    data = json.dumps(runs, ensure_ascii=False, separators=(",", ":"), allow_nan=False)
    page = dirs[0] / "index.html"
    page.write_text(template.replace("/*DATA*/", data.replace("</", "<\\/")))
    print(page)
    return runs


if __name__ == "__main__":
    report([Path(arg) for arg in sys.argv[1:]])
