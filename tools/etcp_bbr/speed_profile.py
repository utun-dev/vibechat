#!/usr/bin/env python3
"""Отдельный замер затрат CPU для отчёта. Нужны GNU gprofng и bench_etcp_packet_cpu."""
import argparse
from collections import Counter
import json
import os
from pathlib import Path
import re
import shutil
from statistics import median
import subprocess

from requirements import TESTS, physical_cores, reserve_bench, run_batch
from requirements_report import build, read_run, write_csv


def collect(folder, repeat, full, adaptive):
    if not shutil.which("gprofng") or not (TESTS/"bench_etcp_packet_cpu").is_file():
        raise SystemExit("Для профиля требуются gprofng и tests/bench_etcp_packet_cpu")
    folder.mkdir(exist_ok=False)
    for seed in range(1, repeat+1):
        trial = (folder, "1.1", "speed", seed, True, 0, full)
        if run_batch([trial], physical_cores()[:1], clock_profile=True, adaptive=adaptive)[0]:
            raise RuntimeError(f"Ошибка запуска gprofng, см. {folder}/1.1-speed-{seed}/run.log")
        d = folder/f"1.1-speed-{seed}"
        with (d/"functions.txt").open("w") as out:
            subprocess.run(["gprofng", "display", "text", "-functions", "-statistics", str(d/"clock.er")],
                           stdout=out, check=True, env=dict(os.environ, LC_ALL="C"))
        with (d/"packet.log").open("w") as out:
            subprocess.run(["./bench_etcp_packet_cpu","50000","1024","checked","off"], cwd=TESTS,
                           stdout=out, stderr=subprocess.STDOUT, check=True, env=dict(os.environ, UTUN_PACKET_CPU_SIZE="1024"))
    # Контроль на том же компьютере без эмулятора и общей очереди событий.
    (folder/"direct").mkdir()
    for seed in range(1,repeat+1):
        for workers in ("0","4"):
            with (folder/"direct"/f"{seed}-{workers}.log").open("w") as out:
                subprocess.run(["./bench_etcp_throughput",workers,"1024","1024","5",workers],
                               cwd=TESTS, stdout=out, stderr=subprocess.STDOUT, check=True)


def area(name):
    """Только собственные отсчёты функции. Вызванная библиотека учитывается в своей строке."""
    if name.startswith("crc32"):
        return "CRC32"
    if "libcrypto.so" in name or name.startswith(("EVP_", "CRYPTO_", "OPENSSL_", "AES_", "sc_")):
        return "Криптография и OpenSSL"
    if "libc.so" in name or name.startswith(("sendto","recvfrom","epoll_", "pthread_", "getpid")):
        return "libc и обёртки системных вызовов"
    if name.startswith(("u_check","u_free","u_malloc","u_calloc","memory_pool","malloc","free","realloc","calloc")):
        return "Память и проверки выделений"
    if name.startswith(("adaptive_", "bbr_", "etcp_bbr_", "udp_probe_", "udp_cruise_")):
        return "BBR"
    if name.startswith("dummynet_"):
        return "Эмулятор"
    if name.startswith(("produce","receive_message","diagnostic_", "observe_packet", "run_for", "snapshot", "__wrap_etcp_")):
        return "Стенд и сбор статистики"
    if "vdso" in name or name.startswith(("get_time_", "clock_gettime", "__wrap_clock_gettime", "uasync_", "timeout_", "process_timeouts")):
        return "Часы и цикл событий"
    if name.startswith(("etcp_", "pkt_", "queue_", "ll_", "add_to_hash", "packet_", "input_queue")):
        return "ETCP, упаковка и очереди"
    return "Остальные функции"


def summarize(folder):
    hist, names, stages = Counter(), Counter(), Counter()
    runs = []
    for path in sorted(folder.glob("*/profile.json")):
        meta, _, _ = read_run(path)
        text = path.with_name("functions.txt").read_text()
        # gprofng -functions выводит четыре поля (секунды и проценты собственного и вложенного времени).
        total = covered = 0
        for line in text.splitlines():
            parts = line.split(None,4)
            if len(parts) != 5 or not re.fullmatch(r"[0-9]+\.[0-9]*",parts[0]):
                continue
            seconds = float(parts[0])
            if not seconds:
                continue
            name = parts[4]
            if name == "<Total>":
                total = seconds
                continue
            covered += seconds
            hist[area(name)] += seconds
            names[name] += seconds
        user, system = [float(re.search(key+r" CPU:\s*([0-9.]+)",text)[1]) for key in ("User","System")]
        if not total or abs(total-covered) > .05 or abs(total-user-system) > .1*(user+system):
            raise ValueError(f"{path} — неполный профиль, сумма {covered}, gprofng {total}, CPU {user+system}")
        packet = path.with_name("packet.log").read_text()
        control = float(re.search(r"CONTROL .*?packets=50000 total_cpu_us_per_message=([0-9.]+)",packet)[1])
        measured = float(re.search(r"BENCH name=data .*?total_cpu_us_per_message=([0-9.]+)",packet)[1])
        costs = {k:float(v) for k,v in re.findall(r"STAGE name=data stage=(\w+) cpu_us_per_message=([0-9.]+)",packet)}
        if not costs or abs(sum(costs.values())-measured) > .02 or "PASS: all payloads" not in packet:
            raise ValueError(f"{path} — неполные интервалы CPU")
        stages.update(costs)
        runs.append(dict(seed=meta["seed"], mbps=meta["app"]/1000, user=user, system=system, samples=round(total*1000/meta["period_ms"]),
                         control=control, measured=measured))
    if not runs:
        raise ValueError(f"Нет профилей в {folder}")
    def shares(counter):
        return [[k,round(v*100/sum(counter.values()),2)] for k,v in counter.most_common()]
    write_csv(folder/"profile_runs.csv",runs)
    write_csv(folder/"profile_functions.csv",[dict(function=k, percent=v, area=area(k)) for k,v in shares(names)])
    direct = []
    for f in sorted((folder/"direct").glob("*.log")):
        log = f.read_text()
        match = re.search(r"RESULT tx=(\d+) rx=(\d+) size=1024 window=1024 .*? Mbps=([0-9.]+)",log)
        if not match or "PASS: all payloads verified" not in log:
            raise ValueError(f"{f} — не удалось проверить контроль без эмулятора")
        direct.append(dict(workers=int(match[1]), mbps=float(match[3]), report_warnings=log.count("loss report queue full")))
    write_csv(folder/"profile_direct.csv",direct)
    result = dict(runs=runs, full=meta["full"], period_ms=meta["period_ms"], direct=direct, groups=shares(hist), top=shares(names)[:15], stages=shares(stages),
                  costs={k:round(v/len(runs),3) for k,v in stages.items()})
    (folder/"profile_summary.json").write_text(json.dumps(result,ensure_ascii=False,indent=2))
    print(folder, "Медиана Мбит/с", median(r["mbps"] for r in runs), result["groups"])
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path, help="Каталог завершённой матрицы с 1.1 High Speed")
    parser.add_argument("--repeat", type=int, default=5)
    parser.add_argument("--report-only", action="store_true")
    args = parser.parse_args()
    root = args.folder.resolve()
    with reserve_bench():
        controls = [json.loads(p.read_text()) for p in root.rglob("1.1-speed-*/result.json")]
        lengths = {c.get("full", True) for c in controls if not c["result"]}
        controllers = {c.get("controller", "bbr") for c in controls if not c["result"]}
        if len(controllers) != 1:
            parser.error("Нужен контроль одного регулятора")
        if args.repeat < 1 or len(lengths) != 1:
            parser.error("Нужен успешный контроль 1.1 High Speed одной длительности и положительное число повторов")
        if not args.report_only:
            collect(root/"cpu", args.repeat, lengths.pop(), controllers == {"adaptive"})
        summarize(root/"cpu")
        build(root)
