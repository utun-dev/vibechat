/* Локальная звуковая петля 48 кГц. Микшер вставляет сигнал прямо в очередной аппаратный запрос.
 * Измеряется время от микшера до получения порции микрофона с началом отклика. Только монотонные часы.
 * Один render, один capture и один collect вне RT. Новый объект на каждый запуск. */
#pragma once
#include "acoustic_signal.h"
#include "audio_event_queue.h"
#include <chrono>

class AcousticLoop {
public:
    struct Stats {
        bool interrupted = false; // Последняя метка попала на сбой, а не на тишину.
        uint64_t detected = 0, missed = 0, broken = 0; // Совпадения, нет отклика, окно с разрывом.
        uint64_t inputGaps = 0, xruns = 0; // Разрывы входа и сбои устройства.
        uint64_t dropped = 0, captured = 0, rendered = 0; // Потерянные окна анализа и позиции устройств.
        double last = -1, median = -1, p95 = -1, minimum = -1, maximum = -1; // мс за последние 60 удачных меток.
    };

    unsigned probes() const { return markers.load(std::memory_order_relaxed); } // Для анимации только реально поставленных в очередь меток.

    // Отметка ставится при записи первого отсчёта в текущий микс, без очереди и ожидания микрофона.
    void render(float* out, unsigned frames, int64_t nowUs = clockUs()) {
        const auto first = rendered.fetch_add(frames);
        if (first >= next) {
            next += period;
            cursor = 0;
            if (!starts.push({nowUs, faults()})) ++dropped;
            ++markers;
        }
        const unsigned n = std::min(frames, unsigned(sweep.size()) - cursor);
        for (unsigned i = 0; i < n; ++i) {
            const float sample = sweep[cursor++] / 32768.f;
            out[2*i] += sample;
            out[2*i+1] += sample;
        }
    }

    // Запоминаем время выдачи реальной порции. Корреляция выполняется позже, её время в замер не входит.
    void capture(const int16_t* pcm, unsigned frames, unsigned channels, bool gap, int64_t nowUs = clockUs()) {
        captured += frames;
        if (gap || !pcm) ++inputGaps;
        Start start;
        while (starts.pop(start)) {
            if (used < acoustic::interval) ++dropped;
            current = start;
            used = 0;
        }
        if (used == acoustic::interval || nowUs < current.timeUs) return;
        const auto elapsed = nowUs - current.timeUs;
        const auto n = std::min(frames, acoustic::interval - used);
        for (unsigned i = 0; i < n; ++i) {
            window.pcm[used+i] = pcm ? pcm[channels*i] : 0;
            window.arrivalUs[used+i] = uint32_t(elapsed);
        }
        used += n;
        if (used == acoustic::interval) {
            window.broken = current.faults != faults() || elapsed > 500000;
            if (!windows.push(window)) ++dropped;
        }
    }

    void xrun() { ++xruns; }

    // Одно окно за вызов. После остановки обоих потоков drain=true собирает все готовые метки.
    Stats collect(bool drain = false) {
        Window w;
        while (windows.pop(w)) {
            stats.last = -1;
            stats.interrupted = w.broken;
            if (w.broken) ++stats.broken;
            else {
                const auto peak = acoustic::locate(sweep, w.pcm.data());
                if (peak.valid()) record(w.arrivalUs[peak.frames]);
                else ++stats.missed;
            }
            if (!drain) break;
        }
        stats.inputGaps = inputGaps;
        stats.xruns = xruns;
        stats.dropped = dropped;
        stats.captured = captured;
        stats.rendered = rendered;
        return stats;
    }

private:
    static int64_t clockUs() {
        return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    uint64_t faults() const { return inputGaps + xruns; }

    void record(unsigned us) {
        stats.last = us / 1000.;
        history[stats.detected++ % history.size()] = stats.last;
        auto sorted = history;
        const auto count = std::min<uint64_t>(stats.detected, history.size());
        std::sort(sorted.begin(), sorted.begin() + count);
        stats.minimum = sorted[0];
        stats.maximum = sorted[count - 1];
        stats.median = (sorted[(count - 1) / 2] + sorted[count / 2]) / 2;
        stats.p95 = sorted[(count * 95 - 1) / 100];
    }

    static constexpr unsigned period = 36007; // ~750 мс, сдвигаем метку относительно периода устройства.
    const acoustic::Sweep sweep = acoustic::makeSweep();
    std::atomic<unsigned> markers{0};
    uint64_t next = 24000; // Полсекунды прогрева, только render.
    unsigned cursor = sweep.size();
    struct Start { int64_t timeUs = 0; uint64_t faults = 0; };
    AudioEventQueue<Start, 12> starts;
    struct Window {
        std::array<int16_t, acoustic::interval> pcm{};
        std::array<uint32_t, acoustic::interval> arrivalUs{};
        bool broken = false;
    };
    AudioEventQueue<Window, 12> windows;
    Start current; // Только capture.
    Window window;
    unsigned used = acoustic::interval;
    std::atomic<uint64_t> inputGaps{0}, xruns{0}, captured{0}, rendered{0}, dropped{0};
    Stats stats; // Один читатель вне RT.
    std::array<double, 60> history{};
};
