#!/usr/bin/env python3
"""Парные испытания действующего ETCP. Запуск из корня описан в README.md."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, replace
import fcntl
import json
import math
import os
from pathlib import Path
import random
import subprocess
import time

TESTS = Path(__file__).resolve().parents[2] / "tests"
MODES = {"speed": 0, "latency": 1, "plain": 2}
PHASES = ("steady", "base", "changed", "restored", "slow", "rise", "high", "fall", "middle", "lower", "low", "recover")
TRACKING = ("linear", "wave", "constant")  # Сравнение обоих регуляторов при полной подаче.


@dataclass(frozen=True)
class Link:
    """RTT и независимая добавка каждого направления в мс, скорости в кбит/с, потери в промилле."""
    rtt: int
    rate: int
    jitter: int = 0
    loss: int = 0
    reverse: int = 0
    revloss: int = 0
    second: int = 0
    second_jitter: int = 0
    second_loss: int = 0
    outage: int = 0  # 1 — HOLD, 2 — DROP последнего пути в обе стороны, 8/9 — HOLD только в одном направлении.

    def params(self):
        return (self.rtt, self.rate, self.reverse or self.rate, self.jitter, self.loss, self.revloss,
                self.second, self.second_jitter, self.second_loss, self.outage)


@dataclass(frozen=True)
class Case:
    title: str
    link: Link
    change: str = ""
    split: int = 0  # 1 — равная доля новых DATA, 2 — скрытые маршруты внутри одного линка
    wifi: int = 0
    burst: int = 0  # 1 — случайные серии DATA. 2 и более — длина каждой из трёх серий потерянных ACK.
    competing: int = 0
    feed: int = 4
    cold: bool = False
    queue: int = 512
    mixed: bool = False  # Чередование размера сообщений при насыщенной подаче.
    periodic: bool = False  # Одно сообщение каждые 20 мс на прогреве, затем полная нагрузка.
    peak_rate: int = 10000  # Верхняя полоса DATA при временном расширении канала, кбит/с.
    glitches: tuple = ()  # Для трансляции 5 Мбит/с пары (длительность в мс, параметры канала на время сбоя).
    resume_rate: int = 0  # Контроль с реальным сужением DATA после паузы. 0 — прежняя полоса.
    resume_delay_ms: int = 0  # Сколько после возврата ACK сохраняется прежняя полоса DATA.


DUAL = Link(50, 5000, second=5000)
WAN = Link(100, 10000, 2, 1)
CASES = {
    "1.1": Case("Гигабит без потерь", Link(2, 1000000)),
    "1.2": Case("Город · 0,1% потерь", Link(5, 50000, 1, 1)),
    "1.3": Case("Город · 2% потерь", Link(5, 50000, 1, 20)),
    "1.4": Case("Переход через 8 мс", Link(5, 20000, 1, 20), "edge"),
    "2.1": Case("Между странами · 50 мс", Link(50, 20000, 1)),
    "2.2": Case("Между странами · 100 мс", WAN),
    "2.3": Case("Между странами · 150 мс", Link(150, 10000, 3, 1)),
    "2.4": Case("Плавающая полоса 3–10 Мбит/с", replace(WAN, loss=0), "sine"),
    "2.5": Case("Сужение 10 → 2 → 10 Мбит/с", WAN, "step"),
    "2.6": Case("Смена маршрута 50 → 150 → 50 мс", Link(50, 10000, 2), "route"),
    "2.7": Case("Линейно 10 → 14 → 10 → 6 Мбит/с · RTT 50 мс", Link(50, 10000, reverse=10000), "linear"),
    "2.8": Case("Синус 10 ± 4 Мбит/с · RTT 50 мс", Link(50, 10000, reverse=10000), "wave"),
    "2.9": Case("Контроль 10 Мбит/с · RTT 50 мс", Link(50, 10000, reverse=10000), "constant"),
    "2.10": Case("Смена пути под нагрузкой · RTT 2 → 650 → 2 мс", Link(2, 1000), "long-route"),
    "3.1": Case("Два скрытых маршрута 50/80 мс", Link(50, 10000), split=2),
    "3.2": Case("Два линка 50/80 мс · поровну", DUAL, split=1),
    "3.3": Case("Два линка 50/80 мс · авто", DUAL),
    "3.4": Case("Два линка 10 + 3 Мбит/с", Link(50, 10000, second=3000)),
    "3.5": Case("Помехи на втором линке", DUAL, "badlink"),
    "3.6": Case("Второй линк недоступен 5 с", DUAL, "cut"),
    "5.1": Case("Нестабильная сеть", Link(100, 5000, 20, 20)),
    "5.2": Case("Плохая связь", Link(200, 3000, 50, 50)),
    "5.3": Case("Очень плохая связь", Link(300, 2000, 100, 100)),
    "5.4": Case("Потери сериями 3–10 пакетов", Link(150, 5000, 10), burst=1),
    "5.5": Case("Плавающее качество", Link(80, 8000, 5), "variable"),
    "5.6": Case("Обрывы на 100–500 мс", Link(100, 5000, 5), "outages"),
    "6.1": Case("Обратно 1 Мбит/с", Link(80, 10000, reverse=1000)),
    "6.2": Case("Обратно 2 Мбит/с", Link(80, 10000, reverse=2000)),
    "6.3": Case("Обратно 1 Мбит/с · RTT 150 мс", Link(150, 10000, reverse=1000)),
    "6.4": Case("Потери 5% на обратном пути", Link(100, 10000, reverse=1000, revloss=50)),
    "6.5": Case("Встречная подача 800 кбит/с", Link(100, 10000, reverse=1000), competing=800),
    "6.6": Case("Обратно 10 → 1 → 10 Мбит/с", Link(150, 10000), "reverse"),
    "6.7": Case("RTT 100 мс · потери DATA 1%, ACK 5%", Link(100, 10000, 1, 10, reverse=1000, revloss=50)),
    "6.8": Case("Город · потери DATA 1%, ACK 5%", Link(8, 20000, 1, 10, reverse=5000, revloss=50)),
    "6.9": Case("Обратно 1 Мбит/с · потери DATA 0,1%, ACK 5%", Link(150, 10000, 2, 1, reverse=1000, revloss=50)),
    "6.10": Case("Дуплекс 10/10 Мбит/с · встречная подача 5 Мбит/с", Link(50, 10000), competing=5000),
    "6.11": Case("Дуплекс 10/10 Мбит/с · потери 1% в обе стороны", Link(50, 10000, 1, 10, revloss=10), competing=5000),
    "6.19": Case("Общий выход с ACK · 1 Мбит/с · встречная подача 980 кбит/с", Link(2, 1000), competing=980),
}
for i, packets in enumerate((2, 4, 8, 16), 12):
    CASES[f"6.{i}"] = Case(f"Обратно 1 Мбит/с · три серии потерь ACK по {packets}", Link(150, 10000, 2, reverse=1000), burst=packets)
# Лимит включает и пакеты на задержке. При 100 Мбит/с за 50 мс в пути до 625 КБ.
CASES["6.16"] = Case("100/10 Мбит/с · RTT 100 мс · потери DATA 1% · очередь 2048", Link(100, 100000, loss=10, reverse=10000), queue=2048)
CASES["6.17"] = replace(CASES["6.15"], title="Три серии потерь по 16 ACK · сужение 10 → 2,5 Мбит/с", change="ack-narrow")
CASES["6.18"] = replace(CASES["6.15"], title="Три серии потерь по 16 ACK · 10 → 2,5 → 10 Мбит/с за 1,2 с", change="ack-dip")
for key in ("6.15", "6.17", "6.18"):
    case = CASES[key]
    CASES[key+"L"] = replace(case, title=case.title+" · потери 1% вперёд", link=replace(case.link, loss=10))
for i, (name, spec) in enumerate((("Свободный эфир", 1), ("Умеренная загрузка", 2), ("Загруженный эфир", 3),
                                  ("Зависания 50–200 мс", 0), ("Смешанные помехи", 4), ("Wi-Fi и RTT 100 мс", 4)), 1):
    for suffix, loss in (("", 0), ("L", 10)):
        CASES[f"4.{i}{suffix}"] = Case(name + (" · потери 1%" if loss else ""), Link(100 if i == 6 else 10, 20000, loss=loss),
                                       "" if spec else "hold", wifi=spec)
CASES["7.1"] = Case("RS · рост потерь и возврат", Link(85, 8000, 0, 10), "rs")
CASES["7.2"] = Case("Гигабит · очередь источника 256", Link(2, 1000000), feed=256)
CASES["7.3"] = Case("Контроль 5.2 · только высокий RTT", Link(200, 3000))
CASES["7.4"] = Case("Контроль 5.2 · джиттер без потерь", Link(200, 3000, 50))
CASES["7.5"] = Case("Контроль 5.2 · потери без джиттера", Link(200, 3000, 0, 50))
CASES["7.6"] = Case("Контроль 6.3 · симметричный канал", Link(150, 10000))
CASES["7.7"] = Case("Контроль 5.3 · только RTT 300 мс", Link(300, 2000), "long")
CASES["7.8"] = Case("Контроль 5.3 · джиттер 100 мс без потерь", Link(300, 2000, 100), "long")
CASES["7.9"] = Case("Контроль 5.3 · потери 10% без джиттера", Link(300, 2000, 0, 100), "long")
for i, rtt in enumerate((2, 10, 50, 200), 1):
    CASES[f"8.{i}"] = Case(f"Рост 0,1 → 30 Мбит/с · RTT {rtt} мс", Link(rtt, 100), "rise")
    for j, rate in enumerate((100, 1000, 3000, 10000, 30000), 1):
        CASES[f"9.{i}{j}"] = Case(f"Старт · {rate} кбит/с · RTT {rtt} мс", Link(rtt, rate), cold=True)
# При просадке DATA до 200 кбит/с постоянные 2 Мбит/с обратно оставляют асимметрию в пределах 10:1.
CASES["8.5"] = Case("Фриз на 500 мс · 10 Мбит/с", Link(30, 10000, reverse=2000), "freeze")
for i, rate in enumerate((200, 1000, 2000), 6):
    CASES[f"8.{i}"] = Case(f"Мобильная сеть · {rate} → 10 000 → {rate} кбит/с", Link(30, rate, reverse=min(10*rate, 10000)), "mobile")
for key, low, high in (("8.7D", 1000, 10000), ("8.8D", 2000, 10000), ("8.7S", 1000, 1100)):
    CASES[key] = Case(f"RTT 200 мс · {low} → {high} → {low} кбит/с", Link(200, low, reverse=10000), "mobile", peak_rate=high)
for key in ("8.4", "8.5", "9.45"):
    CASES[key+"B"] = replace(CASES[key], title=CASES[key].title+" · очередь 2048", queue=2048)
CASES["8.5S"] = replace(CASES["8.5B"], title="Фриз 500 мс · 5 с на 200 кбит/с → 10 Мбит/с", change="slow_resume")


CASES["8.5N"] = replace(CASES["8.5S"], title="Без фриза · 5 с на 200 кбит/с → 10 Мбит/с", change="slow_only")
CASES["8.5L"] = replace(CASES["8.5S"], title="Фриз 500 мс · остаёмся на 200 кбит/с", change="slow_stays")
CASES["9.51"] = Case("Старт · 256 кбит/с · RTT 20 мс", Link(20, 256), cold=True)
CASES["9.52"] = Case("Старт · 512 кбит/с · RTT 4 мс", Link(4, 512), cold=True)
CASES["9.53"] = Case("Разгон · скачок RTT 50 → 56 → 50 мс на 25 мс", Link(50, 30000), "glitch", cold=True)
CASES["9.54"] = Case("Разгон · RTT 50 мс · джиттер 1 мс", Link(50, 30000, 1), cold=True)
CASES["9.55"] = Case("Разгон · RTT 200 мс · джиттер 3 мс", Link(200, 30000, 3), cold=True)
CASES["9.56"] = Case("Удержание · RTT 200 мс · 30 Мбит/с · 60 с", Link(200, 30000), "long", cold=True)

# Контроли 9.54 и 9.55. Отдельно меняем время обратной связи, размер BDP и шум при холодном старте.
for i, (rtt, jitter, rate) in enumerate(((30, 1, 30000), (80, 2, 30000), (100, 1, 30000), (150, 3, 30000),
                                         (50, 1, 10000), (50, 1, 5000), (50, 2, 30000), (50, 1, 100000)), 1):
    CASES[f"9.7{i}"] = Case(f"Разгон · {rate} кбит/с · RTT {rtt} мс · джиттер {jitter} мс",
                             Link(rtt, rate, jitter, reverse=30000), cold=True)
CASES["9.79"] = replace(CASES["9.78"], title=CASES["9.78"].title+" · очередь 2048", queue=2048)

# Как periodic-distant, с одинаковым периодом подачи до начала замера для всех полос.
for i, rate in enumerate((1000, 1500, 2000, 4000, 8000, 12000, 16000, 30000), 1):
    CASES[f"9.8{i}"] = Case(f"После редких DATA · {rate} кбит/с · RTT 200 мс", Link(200, rate), periodic=True)
CASES["9.89"] = Case("После редких DATA · 8 Мбит/с · RTT 200 мс · джиттер 3 мс", Link(200, 8000, 3), periodic=True)
CASES["9.90"] = Case("После редких DATA · 1 Мбит/с · RTT 650 мс", Link(650, 1000), periodic=True)

for i, (rtt, rate, jitter) in enumerate(((2, 30000, 0), (2, 30000, 1), (10, 30000, 1), (2, 3000, 1), (10, 1000, 1)), 1):
    for suffix, mixed in (("",False), ("M",True)):
        label = "96–1024 Б" if mixed else "1024 Б"
        CASES[f"9.6{i}{suffix}"] = Case(f"RTT {rtt} мс · джиттер {jitter} мс · {rate} кбит/с · {label}",
                                      Link(rtt, rate, jitter, reverse=10000), feed=1, cold=True, mixed=mixed)

for key in ("5.2", "5.3"):
    CASES[key+"L"] = replace(CASES[key], title=CASES[key].title+" · 60 с", change="long")
CASES["8.9H"] = Case("Удержание 2 с · 10 Мбит/с", Link(30, 10000), "hold2", queue=4096)
CASES["8.9D"] = replace(CASES["8.9H"], title="Обрыв 2 с · 10 Мбит/с", change="drop2")

# Во время сбоев сохраняем полосу и расписание кадров. Номера HOLD совпадают с network_trial.
VIDEO_KBPS = 5000
VIDEO_LINK = Link(50, 20000)
HOLD_DATA, HOLD_ACK = 8, 9
for key, title, fault in (
    ("10.1", "Контроль без сбоя", VIDEO_LINK),
    ("10.2", "Скачок RTT 50 → 150 → 50 мс", replace(VIDEO_LINK, rtt=150)),
    ("10.3", "Задержаны только DATA", replace(VIDEO_LINK, outage=HOLD_DATA)),
    ("10.4", "Задержаны только ACK", replace(VIDEO_LINK, outage=HOLD_ACK)),
    ("10.5", "Остановлены оба направления", replace(VIDEO_LINK, outage=1)),
    ("10.6", "Джиттер до 50 мс в обе стороны", replace(VIDEO_LINK, jitter=50)),
):
    CASES[key] = Case(title + " · 100 мс", VIDEO_LINK, glitches=((100, fault),))
CASES["10.7"] = Case("Паузы 50, 100 и 250 мс", VIDEO_LINK,
                     glitches=tuple((ms, replace(VIDEO_LINK, outage=1)) for ms in (50, 100, 250)))
DISTANT_VIDEO = Link(150, 20000, jitter=2)
CASES["10.8"] = Case("RTT 150 мс · пауза 250 мс", DISTANT_VIDEO, glitches=((250, replace(DISTANT_VIDEO, outage=1)),))
CASES["10.9"] = replace(CASES["10.5"], title="Пауза 100 мс → шейпер DATA 8 Мбит/с", resume_rate=8000)
CASES["10.10"] = replace(CASES["10.8"], title="RTT 150 мс · пауза 250 мс → шейпер DATA 8 Мбит/с", resume_rate=8000)
CASES["10.11"] = Case("RTT 150 мс · задержаны только ACK на 250 мс", DISTANT_VIDEO,
                      glitches=((250, replace(DISTANT_VIDEO, outage=HOLD_ACK)),))
CASES["10.12"] = replace(CASES["10.11"], title="RTT 150 мс · задержаны ACK на 250 мс → шейпер DATA 8 Мбит/с", resume_rate=8000)
NOISY_VIDEO = replace(DISTANT_VIDEO, jitter=10)
CASES["10.13"] = Case("RTT 150 мс · джиттер 10 мс · задержаны только ACK на 250 мс", NOISY_VIDEO,
                      glitches=((250, replace(NOISY_VIDEO, outage=HOLD_ACK)),))
CASES["10.14"] = replace(CASES["10.13"], title="Как 10.13 · после паузы ACK шейпер DATA 8 Мбит/с", resume_rate=8000)
CASES["10.15"] = replace(CASES["10.12"], title="Как 10.12 · DATA 20 → 8 Мбит/с через 150 мс после возврата ACK", resume_delay_ms=150)
CASES["10.16"] = replace(CASES["10.14"], title="Как 10.14 · DATA 20 → 8 Мбит/с через 150 мс после возврата ACK", resume_delay_ms=150)
NARROW_VIDEO = replace(DISTANT_VIDEO, rate=8000, reverse=20000)
for key, rate, second in (("10.17", 8000, NARROW_VIDEO), ("10.18", 20000, DISTANT_VIDEO)):
    CASES[key] = Case(f"Как 10.15 · повторная пауза ACK на {rate//1000} Мбит/с", DISTANT_VIDEO, "ack-repeat",
                      glitches=((250, replace(DISTANT_VIDEO, outage=HOLD_ACK)), (250, replace(second, outage=HOLD_ACK))),
                      resume_rate=rate)


CASES["11.1"] = Case("Глюкодром · случайные серии помех и возврат на 10 Мбит/с", Link(40, 10000), "random-faults")


def glitch_schedule(link, seed, full):
    """Каждый вид сбоя встретится хотя бы раз. Одно соединение и непрерывный спрос на всю серию."""
    rng = random.Random(seed)
    faults = [
        replace(link, outage=HOLD_DATA), replace(link, outage=HOLD_ACK), replace(link, outage=1),
        replace(link, outage=2), replace(link, loss=rng.randint(10, 100)), replace(link, revloss=rng.randint(20, 200)),
        replace(link, jitter=rng.randint(5, 50)), replace(link, rtt=rng.randint(80, 250)),
        replace(link, rate=rng.randint(1000, 4000), reverse=link.rate),
        replace(link, reverse=rng.randint(1000, 2000)),
    ]
    rng.shuffle(faults)
    plan = [(1, 4000, link)]
    while faults:
        for i in range(min(len(faults), rng.randint(1, 3))):
            # Односторонняя пауза должна застать движение в выбранном направлении.
            if i and faults[-1].outage in (HOLD_DATA, HOLD_ACK):
                break
            fault = faults.pop()
            duration = rng.randint(60, 400) if fault.outage else rng.randint(300, 1500)
            plan.append((2, duration, fault))
        plan.append((3, 15000 if full else 8000, link))
    return plan


def tracking_schedule(link, profile):
    """На каждый срез 25 мс задаём полосу в середине интервала. Обратный шейпер постоянный."""
    if profile == "constant":
        return [(0, 17000, link)]
    plan = [(1, 2000, link)]
    amplitude = link.rate * 0.4
    quarters = ("rise", "fall", "lower", "recover")
    for leg in range(3 if profile == "linear" else 8):
        phase = PHASES.index(quarters[leg % 4])
        for i in range(120):
            t = (i + 0.5) / 120
            delta = (t, 1-t, -t)[leg] if profile == "linear" else math.sin(math.pi * (leg+t) / 2)
            plan.append((phase, 25, replace(link, rate=round(link.rate + amplitude*delta))))
        if profile == "linear":
            plateau = PHASES.index(("high", "middle", "low")[leg])
            rate = round(link.rate + (1-leg)*amplitude)
            plan.append((plateau, 2000, replace(link, rate=rate)))
    if profile == "wave":
        plan.append((3, 2000, link))
    return plan


def schedule(case, seed, full=False):
    """Фазы задаются на одних часах, изменение параметров не очищает очереди."""
    link, key = case.link, case.change
    if key == "random-faults":
        return glitch_schedule(link, seed, full)
    if key == "ack-dip":
        # Сужается только DATA. Вторая и третья серии потерь ACK придут уже на восстановленном канале.
        return [(1, 2200, link), (2, 1200, replace(link, rate=2500)), (3, 11600, link)]
    if key == "ack-narrow":
        # Через 200 мс от начала первой серии. Оставляем шкалу времени и подачу кадров как в 6.15.
        return [(0, 2200, link), (0, 12800, replace(link, rate=2500))]
    if case.glitches:
        # Сдвиг относительно кадров 30 Гц даёт четыре положения сбоя на сетке 25 мс.
        plan = [(1, 4000 + 25*(seed % 4), link)]
        for i, (duration, fault) in enumerate(case.glitches):
            last = i+1 == len(case.glitches)
            recovery = (15000 if full else 8000) if last else 2000
            if last:
                # На сетке 25 мс останавливаем источник через 25 мс после выпуска последнего кадра.
                # Иначе при 30 кадрах/с на передачу кадра в ETCP иногда остаётся всего 8 мс.
                elapsed = sum(ms for _,ms,_ in plan) + duration
                recovery += (25 - elapsed) % 100
            after = replace(link, rate=case.resume_rate, reverse=link.rate) if case.resume_rate else link
            plan.append((2, duration, fault))
            if key == "ack-repeat" and not last:
                # После первого сбоя повторяем 10.15. За секунду до второй паузы полоса остаётся узкой или возвращается.
                plan.extend([(3, 150, link), (3, 2000, NARROW_VIDEO), (3, 1000, after)])
                continue
            if case.resume_delay_ms:
                # Восстановление одно. Сдвигаем только шейпер, оставляем длительность и сетку кадров.
                plan.append((3, case.resume_delay_ms, link))
            plan.append((3, recovery - case.resume_delay_ms, after))
        return plan
    if key in TRACKING:
        return tracking_schedule(link, key)
    if key == "glitch":
        return [(0, 160, link), (0, 25, replace(link, rtt=56)), (0, 14815, link)]
    if key == "long":
        return [(0, 60000, link)]
    if key in ("hold2","drop2"):
        return [(1, 10000, link), (2, 2000, replace(link, outage=1 if key=="hold2" else 2)), (3, 15000, link)]
    if not key:
        # В тяжёлых сетях задержка и число несобранных кадров продолжают расти после восьмой секунды.
        seconds = 15
        if not full and link.rate > 100:
            if link.rate == 1000000:
                seconds = 6
            elif case.cold:
                # На длинном пути с большим BDP при 8 с ещё идёт разгон. Оставляем время на подтверждение T98.
                if link.rtt < 150 or link.rate < 30000:
                    seconds = 10 if link.rtt >= 150 else 8
            elif link.rtt <= 150 and link.jitter <= 3 and not case.burst and case.wifi <= 2:
                seconds = 10 if link.rtt >= 100 or link.second or case.wifi else 8
        return [(0, seconds*1000, link)]
    # Сохраняем доли фаз при смене полосы и целые периоды синусоиды. Для поздних эффектов оставляем полное время.
    base, changed, restored = 15, 30, 30
    if not full:
        if key in ("step", "sine", "badlink", "hold", "reverse"):
            base, changed, restored = 10, 20, 20
        elif key == "edge":
            base, changed, restored = 8, 15, 12
        elif key in ("freeze", "slow_resume", "slow_only", "slow_stays"):
            restored = 15
        elif key == "mobile" and link.rate > 200:
            changed, restored = 20, 15
    rng = random.Random(seed)
    middle = []
    if key == "long-route":
        return [(1, 5000, link), (2, 30000, replace(link, rtt=650)), (3, 15000, link)]
    if key == "rise":
        return [(1, 15000, link), (2, 30000, replace(link, rate=30000))]
    if key in ("freeze", "slow_resume", "slow_only", "slow_stays"):
        if key != "slow_only":
            middle.append((2, 500, replace(link, outage=1)))
        if key != "freeze":
            # Меняем полосу только для DATA. Очередь и обратная полоса сохраняются.
            slow = replace(link, rate=200)
            middle.append((4, 5000 if key != "slow_stays" else 5000 + restored*1000, slow))
            if key == "slow_stays":
                return [(1, base*1000, link), *middle]
    elif key == "mobile":
        middle = [(2, changed*1000, replace(link, rate=case.peak_rate))]
    elif key in ("hold", "outages"):
        period = 2000 if key == "hold" else 5000
        for _ in range(changed*1000//period):
            length = rng.randint(50, 200) if key == "hold" else rng.randint(100, 500)
            before = rng.randint(100, period-length-100)
            middle.extend([(2, before, link), (2, length, replace(link, outage=1 if key == "hold" else 2)),
                           (2, period-before-length, link)])
    elif key == "sine":
        for i in range(4*changed):  # Только целые периоды по 10 с.
            rate = round(6500 + 3500*math.cos(2*math.pi*i/40))
            middle.append((2, 250, replace(link, rate=rate, reverse=link.rate)))
    elif key == "variable":
        for _ in range(15):
            middle.append((2, 2000, Link(rng.randint(80, 250), rng.randint(2000, 8000), rng.randint(5, 60), rng.randint(0, 80))))
    elif key == "rs":
        middle = [(2, 10000, replace(link, loss=loss)) for loss in (30, 60, 100)]
    else:
        changes = dict(edge=dict(rtt=12), step=dict(rate=2000, reverse=link.rate), reverse=dict(reverse=1000), route=dict(rtt=150),
                       badlink=dict(second_jitter=30, second_loss=50), cut=dict(outage=2))
        duration = 5000 if key == "cut" else changed*1000
        middle = [(2, duration, replace(link, **changes[key]))]
    return [(1, base*1000, link), *middle, (3, restored*1000, link)]


def run(job, clock_profile=False, adaptive=True, causes=False):
    folder, key, mode, seed, real, load, full = job
    case = CASES[key]
    if case.glitches:
        if mode == "speed" or load:
            raise ValueError(f"{key} — требуется видео с фиксированной подачей без --load")
        source = VIDEO_KBPS
    else:
        saturated = case.change in TRACKING or case.change == "random-faults"
        rate = (case.link.rate + case.link.second)*load//100 if load else (0 if saturated else 1500)
        source = rate if mode != "speed" else 0
    ident = f"{key}-{mode}-{seed}" + (f"-load{load}" if load else "")
    target = folder / ident
    target.mkdir()
    plan = schedule(case, seed, full or bool(load))
    with (target / "plan.txt").open("w") as f:
        print(len(plan), MODES[mode], source, case.split, case.wifi, case.burst, case.competing, case.feed,
              int(case.cold), case.queue, file=f)
        for phase, ms, config in plan:
            print(phase, ms, *config.params(), file=f)
    env = {k:v for k,v in os.environ.items() if not k.startswith(("UTUN_MULTIPATH_", "UTUN_TEST_"))}
    model = os.environ.get("UTUN_BBR_PROBE_MODEL", "auto") if adaptive else "stock"
    env.update(UTUN_MULTIPATH_PROBE_MODEL=model, UTUN_MULTIPATH_DIAG_MS="25", UTUN_MULTIPATH_DIAG=str(target / "data.csv"),
               UTUN_MULTIPATH_SCHEDULE=str(target / "plan.txt"), UTUN_MULTIPATH_DELIVERY=str(target / "delivery.csv"))
    if causes:
        env["UTUN_MULTIPATH_CAUSES"] = str(target / "causes.csv")
    if case.mixed:
        env["UTUN_MULTIPATH_MIXED"] = "1"
    if case.periodic:
        env["UTUN_MULTIPATH_PERIODIC"] = "1"
    if real:
        env["UTUN_TEST_REAL_TIME"] = "1"
    binary = "./test_etcp_multipath" if adaptive else "./bench_etcp_legacy"
    command = [binary, "internet", key, str(seed), "0", "0"]
    # На этом стенде при 10 мс gprofng теряет часть отсчётов. Проверка покрытия в speed_profile обязательна.
    period_ms = 100
    if clock_profile:
        command = ["gprofng", "collect", "app", "-p", str(period_ms), "-a", "off", "-o", str(target/"clock.er"), *command]
    before = time.monotonic()
    with (target / "run.log").open("w") as log:
        proc = subprocess.Popen(command, cwd=TESTS, stdout=log, stderr=subprocess.STDOUT, env=env)
        _, status, usage = os.wait4(proc.pid, 0)
        proc.returncode = os.waitstatus_to_exitcode(status)
    result = dict(case=key, title=case.title, mode=mode, seed=seed, source=source, real=real, load=load, full=full,
                  model=model, controller="adaptive" if adaptive else "bbr", affinity=sorted(os.sched_getaffinity(0)),
                  seconds=round(time.monotonic()-before, 3), cpu=round(usage.ru_utime+usage.ru_stime, 3), result=proc.returncode)
    if clock_profile:
        result["period_ms"] = period_ms
    (target/("profile.json" if clock_profile else "result.json")).write_text(json.dumps(result, ensure_ascii=False))
    print(ident, "exit", proc.returncode, "wall", result["seconds"], flush=True)
    return proc.returncode


def physical_cores():
    """Один логический CPU от каждого доступного ядра. Приоритет у ядер с большей частотой."""
    cores = {}
    for cpu in sorted(os.sched_getaffinity(0)):
        sys = Path(f"/sys/devices/system/cpu/cpu{cpu}")
        siblings = sys/"topology/thread_siblings_list"
        freq = sys/"cpufreq/cpuinfo_max_freq"
        key = siblings.read_text().strip() if siblings.exists() else str(cpu)
        cores.setdefault(key, (int(freq.read_text()) if freq.exists() else 0, cpu))
    return [cpu for _,cpu in sorted(cores.values(), key=lambda pair: -pair[0])]


def run_batch(jobs, cores, clock_profile=False, adaptive=True, causes=False):
    if not jobs:
        return []
    cores = cores[:len(jobs)]
    results = [None] * len(jobs)

    def worker(index):
        # Одинаковый план обеих серий попадает на те же CPU независимо от времени работы регулятора.
        os.sched_setaffinity(0, {cores[index]})
        for i in range(index, len(jobs), len(cores)):
            results[i] = run(jobs[i], clock_profile, adaptive, causes)

    print(f"Прогонов {len(jobs)}, по одному процессу на CPU {cores}", flush=True)
    with ThreadPoolExecutor(max_workers=len(cores)) as pool:
        list(pool.map(worker, range(len(cores))))
    return results


def reserve_bench():
    """Серии из этого каталога и профиль CPU не создают нагрузку друг другу."""
    handle = open(__file__, "rb")
    print("Ожидание свободного стенда ETCP", flush=True)
    fcntl.flock(handle, fcntl.LOCK_EX)
    return handle


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("--cases", nargs="+", choices=sorted(CASES), default=sorted(CASES))
    parser.add_argument("--modes", nargs="+", choices=MODES, default=["speed","latency"])
    parser.add_argument("--repeat", type=int, default=5)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--jobs", type=int, default=6, help="Предел параллельных запусков на разных физических ядрах")
    parser.add_argument("--load", type=int, choices=[50,75,90], default=0)
    parser.add_argument("--real", action="store_true")
    parser.add_argument("--full", action="store_true", help="Полные интервалы для проверки поздних эффектов")
    parser.add_argument("--causes", action="store_true", help="Журнал очередей, доставки и ACK в causes.csv для разбора задержек")
    parser.add_argument("--measure-only", action="store_true")
    parser.add_argument("--max-catchup-ms", type=int, help="Провалить проверку видео при пропуске кадра или превышении времени возврата")
    parser.add_argument("--max-recovery-ms", type=int, help="11.1 · срок устойчивого восстановления после каждой серии помех, по умолчанию 5000 мс")
    controller = parser.add_mutually_exclusive_group()
    controller.add_argument("--adaptive", dest="adaptive", action="store_true", help="штатный адаптивный BBR (по умолчанию)")
    controller.add_argument("--legacy", dest="adaptive", action="store_false", help="контрольная сборка прежнего BBR")
    parser.set_defaults(adaptive=True)
    parser.add_argument("--probe-model", choices=["auto","step","ramp","brake","forecast"],default="auto",
                        help="Для сравнения механизмов High Speed на адаптивном стенде")
    args = parser.parse_args()
    if args.probe_model != "auto" and (not args.adaptive or args.modes != ["speed"]):
        parser.error("Контрольные модели сравниваются с --adaptive --modes speed")
    if args.causes and (not args.adaptive or any(key.startswith("8.5") for key in args.cases)):
        parser.error("Для --causes выберите конкретные сценарии адаптивного BBR без 8.5 (у него отдельная трассировка)")
    os.environ["UTUN_BBR_PROBE_MODEL"] = args.probe_model
    if min(args.repeat,args.jobs,args.seed) < 1 or args.load and "speed" in args.modes:
        parser.error("Нужны положительные параметры. Для --load задайте --modes latency и/или plain")
    folder = args.folder.resolve()
    folder.mkdir(parents=True, exist_ok=False)
    jobs = [(folder, key, mode, seed, args.real or key in ("1.1", "7.2"), args.load, args.full)
            for seed in range(args.seed,args.seed+args.repeat) for key in args.cases for mode in args.modes
            if (mode == "speed" or not key.startswith(("7.2", "8.", "9.")))
            and not (CASES[key].glitches and (mode == "speed" or args.load))
            and not (CASES[key].change == "random-faults" and (args.load or not args.adaptive))]
    if not jobs:
        parser.error("Нет подходящих сценариев")
    if args.max_recovery_ms is None:
        args.max_recovery_ms = 5000
    elif args.max_recovery_ms < 0 or args.measure_only or not any(job[1] == "11.1" for job in jobs):
        parser.error("--max-recovery-ms требует неотрицательного времени, отчёта и сценария 11.1")
    if args.max_catchup_ms is not None and (args.measure_only or args.max_catchup_ms < 0 or not any(CASES[j[1]].glitches for j in jobs)):
        parser.error("--max-catchup-ms требует неотрицательного времени, отчёта и хотя бы одного теста трансляции 10.x")
    # Обычные часы и профилирование требуют отдельного замера без соседней нагрузки.
    cores = physical_cores()
    before = time.monotonic()
    with reserve_bench():
        started = time.monotonic()
        results = run_batch([job for job in jobs if job[4]], cores[:1], adaptive=args.adaptive, causes=args.causes)
        results.extend(run_batch([job for job in jobs if not job[4]], cores[:args.jobs], adaptive=args.adaptive, causes=args.causes))
        measured = time.monotonic()
        if not args.measure_only:
            from requirements_report import build
            runs = build(folder)
            for run in runs:
                if run["case"] != "11.1":
                    continue
                if run.get("error"):
                    print(f'{run["id"]} — ошибка стенда, восстановление не проверено. {run["error"]}')
                    results.append(1)
                    continue
                if not run["glitch_ready"]:
                    print(f'{run["id"]} — не подтверждена исходная скорость на свободном канале')
                    results.append(1)
                    continue
                delay = run["recovery_ms"]
                result = f'максимум {delay:.1f} мс' if delay is not None else 'нет полного восстановления'
                print(f'{run["id"]} — восстановлено {run["recovered"]}/{run["episodes"]}, {result}, предел {args.max_recovery_ms} мс')
                if delay is None or delay > args.max_recovery_ms:
                    for phase in run["phases"]:
                        if phase["phase"] == "restored" and (phase["recovery_ms"] is None or phase["recovery_ms"] > args.max_recovery_ms):
                            print(f'  Возврат канала на {phase["begin"]/1e6:.3f} с, последнее ограничение — {phase["last_limit"]}')
                    results.append(1)
            if args.max_catchup_ms is not None:
                for run in runs:
                    if not run.get("video_events"):
                        continue
                    if run["missing"] or not run["video_recovered"] or run["catchup_ms"] > args.max_catchup_ms:
                        print(f'{run["id"]} — не пройдена проверка видео за {args.max_catchup_ms} мс, '
                              f'исходный поток стабилен={run["video_ready"]}, возврат={run["catchup_ms"]} мс, пропусков={run["missing"]}')
                        results.append(1)
    print(f"Ожидание {started-before:.1f} с, измерения {measured-started:.1f} с, отчёт {time.monotonic()-measured:.1f} с")
    return int(any(results))


if __name__ == "__main__":
    raise SystemExit(main())
