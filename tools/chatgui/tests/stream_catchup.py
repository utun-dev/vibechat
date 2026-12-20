#!/usr/bin/env python3
"""Linux. Два реальных узла test_stream_view в отдельных netns, задержка между их IP-интерфейсами."""
import argparse
import collections
import contextlib
import csv
import fcntl
import hashlib
import json
import os
from pathlib import Path
from statistics import median
import random
import select
import socket
import struct
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
IP = {"tx": "10.77.0.1", "rx": "10.77.0.2"}


def us():
    return time.monotonic_ns() // 1000


def endpoint(role, binary):
    # Только в новом пространстве сети. После передачи дескриптора пакетами распоряжается родитель.
    control = socket.socket(fileno=int(os.environ["UTUN_CATCHUP_FD"]))
    tun = os.open("/dev/net/tun", os.O_RDWR | os.O_NONBLOCK)
    fcntl.ioctl(tun, 0x400454ca, struct.pack("16sH22x", b"vc0", 0x1001))  # TUNSETIFF, IFF_TUN | IFF_NO_PI
    for cmd in ("link set lo up", "addr add " + IP[role] + "/24 dev vc0", "link set vc0 mtu 1500 up"):
        subprocess.run(["ip", *cmd.split()], check=True)
    socket.send_fds(control, [b"tun"], [tun])
    os.close(tun)
    test = "networkViewer" if role == "rx" else "networkCatchupPublisher"
    os.execv(binary, [str(binary), test])


def plan(seed, quick, jitter_mode, step_only, baseline, reserve=False, backlog=False):
    rng = random.Random(seed)
    scenes, events = [], []
    start = 0

    def add(title, seconds, pauses, kind="net"):
        nonlocal start
        scenes.append(dict(title=title, start=start, end=start + seconds * 1000))
        for at, duration in pauses:
            events.append(dict(t=start + round(at * 1000), ms=duration, kind=kind))
        start += seconds * 1000

    if backlog:
        add("Ровный канал", 2, [])
        add("Пауза подачи PCM", 1, [(0, 1000)], "pcm")
        add("Возврат к эфиру", 11, [])
    elif reserve:
        add("Ровный канал", 4, [])
        add("Паузы по 50 мс", 19, [(t, 50) for t in (1, 6, 10, 13, 15, 16, 17, 18)])
        add("Возврат к эфиру", 14, [])
    elif baseline:
        add("Без помех", 20, [])
    elif step_only:
        add("80 → 30 мс", 19, [(6, 40), (8, 70), (10, 25), (11, 55)])
    elif quick:
        add("Проверка канала", 4, [(1, 50)])
        add("Декодер", 2, [(0.5, 80)], "video")
        add("Буфер PCM", 2, [(0.5, 100)], "pcm")
    else:
        add("Джиттер", 19, [(2 + i * 2, rng.randint(0, 80)) for i in range(8)])
        add("80 → 30 мс", 19, [(6, 40), (8, 70), (10, 25), (11, 55)])
        add("10 → 100 мс", 34, [(2 + 3 * i, 10 + 10 * i) for i in range(10)])
        add("Чаще по 50 мс", 23, [(t, 50) for t in (2, 7, 11, 14, 16, 17, 18, 19)])
        stalls = [(2, 15), (5, 50), (8, 100), (11, 160)]
        add("Видеодекодер", 16, stalls, "video")
        add("Буфер PCM", 16, stalls, "pcm")
    # Коррелированный джиттер на TX. Резкие ступени можно включить отдельно для проверки таймаутов ETCP.
    return dict(seed=seed, quick=quick, jitter_mode=jitter_mode, scenes=scenes, events=events, duration=start,
                reserve=reserve, baseline=baseline, backlog=backlog,
                step=9000 if step_only else None if quick or baseline or reserve or backlog else scenes[1]["start"] + 9000,
                step_only=step_only,
                jitter=[rng.randint(-10000, 10000) for _ in range(scenes[0]["end"] // 40 + 2)])


def delay_us(test, elapsed, rng):
    if test["baseline"] or test.get("reserve") or test.get("backlog"):
        return 30000
    if test["step_only"]:
        return 80000 if elapsed < test["step"] * 1000 else 30000
    if elapsed < 0:
        return 30000
    if elapsed < test["scenes"][0]["end"] * 1000:
        if test["jitter_mode"] == "packet":
            return 30000 + rng.randint(-10000, 10000)
        abrupt = test["jitter_mode"] == "abrupt"
        k, phase = divmod(elapsed, 40000 if abrupt else 150000)
        a, b = test["jitter"][k:k+2]
        return 30000 + a + (0 if abrupt else (b-a)*phase//150000)
    if test["step"] and elapsed < test["scenes"][1]["end"] * 1000:
        return 80000 if elapsed < test["step"] * 1000 else 30000
    return 0


class Node:
    def __init__(self, resources, role, binary, work, out):
        self.role = role
        self.control, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        resources.callback(self.control.close)
        env = dict(os.environ, UTUN_CATCHUP_FD=str(child.fileno()), QT_QPA_PLATFORM="offscreen",
                   UTUN_TEST_STREAM_BIND=IP[role], XDG_SESSION_TYPE="x11", XDG_RUNTIME_DIR=str(work / role))
        (work / role).mkdir(mode=0o700)
        env["UTUN_TEST_STREAM_" + ("INVITE" if role == "rx" else "JOIN")] = str(work / "invite")
        log = resources.enter_context((out / (role + ".log")).open("wb"))
        with child:
            self.proc = subprocess.Popen(["unshare", "-Urn", sys.executable, __file__, "--endpoint", role,
                                          "--binary", str(binary)], cwd=work, env=env, pass_fds=(child.fileno(),),
                                         stdout=log, stderr=subprocess.STDOUT)
        resources.callback(self.close)
        self.control.settimeout(8)
        msg, fds, _, _ = socket.recv_fds(self.control, 16, 1)
        if msg != b"tun" or len(fds) != 1:
            raise RuntimeError(f"{role}: ошибка TUN, см. {log.name}")
        self.tun = fds[0]
        resources.callback(os.close, self.tun)
        self.control.setblocking(False)

    def close(self):
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(3)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()


def run(test, work, out, binary):
    with contextlib.ExitStack() as stack:
        rx = Node(stack, "rx", binary, work, out)
        invite = work / "invite"
        timeout = us() + 15000000
        while not invite.exists() or not invite.stat().st_size:
            if rx.proc.poll() is not None or us() > timeout:
                raise RuntimeError("Нет приглашения от плеера, см. rx.log")
            time.sleep(.01)
        tx = Node(stack, "tx", binary, work, out)
        net = csv.writer(stack.enter_context((out / "network.csv").open("w")))
        net.writerow(["in_us", "out_us", "role", "bytes", "delay_us", "queued", "fifo_due_us"])
        stats = stack.enter_context((out / "control.log").open("w", buffering=1))

        def log(*parts):
            print(us(), *parts, file=stats)
            if parts[0] not in ("tx", "rx"):
                print(*parts, flush=True)

        nodes = (rx, tx)
        readers = [n.control for n in nodes] + [n.tun for n in nodes]
        queue = collections.deque()
        planned = collections.deque(test["events"])
        jitter = random.Random(test["seed"])
        outstanding = {}
        stamp = 0
        timeout = us() + 45000000
        next_stats = us() + 1000000
        hold = 0
        ending = False
        counts = dict(tx=0, rx=0)
        scene = -1
        while readers:
            now = us()
            if now > timeout:
                raise RuntimeError(f"Таймаут, см. {out}/control.log, rx.log и tx.log")
            if not ending and now >= next_stats:
                for node in nodes:
                    node.control.send(b"stats")
                next_stats = now + 100000
            elapsed = now - stamp if stamp else -1
            if stamp and not ending:
                if scene + 1 < len(test["scenes"]) and elapsed >= test["scenes"][scene+1]["start"] * 1000:
                    scene += 1
                    log("scene", scene + 1, test["scenes"][scene]["title"])
                while planned and planned[0]["t"] * 1000 <= elapsed:
                    e = planned.popleft()
                    kind = e["kind"]
                    log("command", kind, e["ms"], "ms", "at", elapsed)
                    if kind == "net":
                        hold = now + e["ms"] * 1000
                        e.update(begin=now, end=hold)
                    else:
                        if kind in outstanding:
                            raise RuntimeError("Нет подтверждения " + kind)
                        outstanding[kind] = e
                        rx.control.send(f"{kind} {e['ms']}".encode())
                if elapsed >= test["duration"] * 1000:
                    if outstanding:
                        raise RuntimeError("Пропущенные события " + str(outstanding))
                    for node in nodes:
                        node.control.send(b"stop")
                    ending = True
                    timeout = now + 10000000
            # FIFO: на ступени 80 → 30 мс сокращается и срок уже летящих пакетов.
            while queue and now >= max(hold, queue[0][0]):
                due, arrival, packet, delay = queue.popleft()
                if os.write(rx.tun, packet) != len(packet):
                    raise RuntimeError("Неполная доставка IP-пакета")
                now = us()
                counts["tx"] += 1
                net.writerow([arrival, now, "tx", len(packet), delay, len(queue), due])
            wake = now + 10000
            if queue:
                wake = min(wake, max(hold, queue[0][0]))
            if stamp and planned:
                wake = min(wake, stamp + planned[0]["t"] * 1000)
            ready, _, _ = select.select(readers, [], [], max(0, wake - us()) / 1e6)
            for node in nodes:
                if node.control in ready:
                    message = node.control.recv(1024)
                    if not message:
                        if not ending:
                            raise RuntimeError(f"Остановился {node.role}, см. {out}/{node.role}.log")
                        readers.remove(node.control)
                        readers.remove(node.tun)
                        continue
                    topic, *data = message.decode().split()
                    log(topic, *data)
                    if topic == "ready":
                        stamp = us() + 3000000
                        test["origin_us"] = stamp
                        timeout = stamp + test["duration"] * 1000 + 5000000
                    elif topic in outstanding:
                        outstanding.pop(topic).update(begin=int(data[0]), end=int(data[1]))
                if node.tun not in ready:
                    continue
                packet = os.read(node.tun, 65536)
                at = us()
                peer = rx if node is tx else tx
                if packet[0] >> 4 != 4 or packet[16:20] != socket.inet_aton(IP[peer.role]):
                    continue
                if node is rx:
                    if os.write(tx.tun, packet) != len(packet):
                        raise RuntimeError("Неполная доставка обратного пакета")
                    counts["rx"] += 1
                    net.writerow([at, us(), "rx", len(packet), 0, 0, at])
                else:
                    delay = delay_us(test, at - stamp if stamp else -1, jitter)
                    due = max(at + delay, queue[-1][0] if queue else 0)
                    if stamp and test["step"]:
                        step = stamp + test["step"] * 1000
                        zero = stamp + (test["duration"] if test["step_only"] else test["scenes"][1]["end"]) * 1000
                        if at < step <= due:
                            due = max(step, at + 30000)
                        if at < zero <= due:
                            due = zero
                    queue.append((due, at, packet, delay))
        for node in nodes:
            if node.proc.wait(5):
                raise RuntimeError(f"Ошибка узла {node.role}, см. {out}/{node.role}.log")
        if not min(counts.values()):
            raise RuntimeError(f"Пустой канал {counts}")
        log("ip_packets", counts)
        test["counts"] = counts


def check_jitter(data):
    """Проверяем выдачу до снятия задержки, включая остановку до конца прогона и подмену PCM."""
    end = data["duration"]
    video = [r[0] for r in data["f"]]
    pcm = [r[0] for r in data["a"] if r[17] > 0]
    media = sum(r[17] for r in data["a"])

    def gap(times):
        return max(b-a for a, b in zip([0, *times], [*times, end]))

    print(f"Jitter {data['mode']} seed={data['seed']} video={len(video)} PCM={media:.0f}/{end} ms "
          f"max_gap_ms={gap(video):.1f}/{gap(pcm):.1f}")
    if max(gap(video), gap(pcm)) > 500 or len(video) < .98 * end * 30/1000 or media < .95 * end:
        raise SystemExit("После джиттера нарушена непрерывность или полнота выдачи видео и PCM")


def check_backlog(data):
    """Проверяем именно возврат к эфиру. Полная выдача с отстающим звуком не считается успехом."""
    resume = data["events"][0][1]
    audio = [r for r in data["a"] if r[0] >= resume]
    end = data["duration"] - 2000
    tail = [r for r in audio if r[0] >= end and r[17]]
    video = [r for r in data["f"] if r[0] >= end]
    if len(video) < 55 or sum(r[17] for r in tail) < 1950:
        raise SystemExit("В конце проверки не хватает видео или исходного PCM")
    audio_age = median(r[5] for r in tail)
    video_age = median(r[1] for r in video)
    gain = sum(r[10] for r in audio)
    print(f"Backlog gain_ms={gain:.1f} audio_ms={audio_age:.1f} video_ms={video_age:.1f} delta_ms={audio_age-video_age:.1f}")
    # Ожидание нового KEY и сброс старого звука могли бы скрыть ошибку догона.
    if gain < 850 or max(audio_age, video_age) > 150 or abs(audio_age - video_age) > 50:
        raise SystemExit("После паузы PCM плеер не догнал эфир плавным ускорением")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, default=HERE.parent / "build/test_stream_view")
    parser.add_argument("--endpoint", choices=IP, help=argparse.SUPPRESS)
    parser.add_argument("--video", type=Path, default=HERE.parent / "build/motion-work/scene.mp4")
    parser.add_argument("--audio", type=Path)
    parser.add_argument("--out", type=Path, default=Path.home() / "codex-results" / time.strftime("catchup-%Y%m%d-%H%M%S"))
    parser.add_argument("--seed", type=int, default=7321)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--quick", action="store_true")
    mode.add_argument("--reserve", action="store_true", help="30 мс, восемь пауз по 50 мс, затем 14 секунд восстановления")
    mode.add_argument("--check-backlog", action="store_true", help="Проверить догон после секундной паузы подачи PCM на канале 30 мс")
    mode.add_argument("--baseline", action="store_true", help="20 секунд при 30 мс без джиттера и пауз")
    parser.add_argument("--jitter", choices=("packet", "abrupt", "smooth"), default="packet",
                        help="Случайный на пакет до FIFO, ступени по 40 мс или интерполяция по 150 мс")
    mode.add_argument("--step-only", action="store_true", help="Отдельное соединение для ступени 80 → 30 мс")
    mode.add_argument("--check-jitter", action="store_true", help="Проверить показ и реальный PCM на первых 38 с до снятия задержки")
    args = parser.parse_args()
    if args.endpoint:
        endpoint(args.endpoint, args.binary)
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    if any(out.iterdir()):
        parser.error(f"Каталог для результатов должен быть пустым: {out}")
    test = plan(args.seed, args.quick, args.jitter, args.step_only, args.baseline, args.reserve, args.check_backlog)
    if args.check_jitter:
        test["scenes"] = test["scenes"][:2]
        test["duration"] = test["scenes"][-1]["end"]
        test["events"] = [e for e in test["events"] if e["t"] < test["duration"]]
    base = Path.home() / "codex-tmp"
    base.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="stream-catchup-", dir=base) as tmp:
        work = Path(tmp)
        audio = args.audio or next((HERE.parents[1] / "aec-hardware-test").glob("*.mp3"), None)
        if not args.video.is_file() or not audio or not audio.is_file():
            parser.error("Укажите существующие ролик и аудиозапись через --video и --audio")
        ffmpeg = ["ffmpeg", "-v", "error", "-nostdin"]
        subprocess.run([*ffmpeg, "-i", args.video, "-vf", "fps=30,scale=640:360", "-t", "8",
                        "-pix_fmt", "nv12", "-f", "rawvideo", work / "video.nv12"], check=True)
        subprocess.run([*ffmpeg, "-i", audio, "-ar", "48000", "-ac", "2", "-t", "140",
                        "-f", "s16le", work / "audio.pcm"], check=True)
        test["media"] = {name: {"source": src.name, "bytes": (work / name).stat().st_size,
                                "sha256": hashlib.sha256((work / name).read_bytes()).hexdigest()}
                         for name, src in (("video.nv12", args.video), ("audio.pcm", audio))}
        try:
            run(test, work, out, args.binary.resolve())
        finally:
            (out / "plan.json").write_text(json.dumps(test, ensure_ascii=False, indent=2))
            for name in ("audio.csv", "video.csv", "reserve.csv"):
                if (work / name).exists():
                    (out / name).write_bytes((work / name).read_bytes())
    sys.dont_write_bytecode = True
    from stream_catchup_report import report
    runs = report([out])
    if args.check_jitter:
        check_jitter(runs[0])
    if args.check_backlog:
        check_backlog(runs[0])


if __name__ == "__main__":
    main()
