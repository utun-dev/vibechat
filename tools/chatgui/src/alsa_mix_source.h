/* Источник ALSA для локального декодера или callback, который может блокироваться.
 * Создаётся в GUI на один запуск выхода. Производитель заполняет свою очередь до заданного
 * запаса. Только mix() вызывается из RT-потока. Уничтожать после отключения от микшера. */
#pragma once
#include "mix_pcm_queue.h"
#include "stream_mix_timing.h"
#include "debug_config.h"
#include <array>
#include <chrono>
#include <functional>
#include <thread>

class AlsaMixSource {
public:
    using Render = std::function<void(float*, unsigned, const StreamMixTiming&)>;

    // id для диагностики (0 — локальный граф). reserve задаётся источником в кадрах 48 кГц.
    // render заполняет нулевой стереобуфер для указанного времени вывода.
    using Clock = MixPcmQueue::Clock;
    static constexpr unsigned MinReserve = 120; // Четыре порции микшера, включая начальное заполнение.
    AlsaMixSource(uint64_t id, unsigned reserve, Render render, Clock clock = Clock::Live,
                  PcmUnderrun::Mode mode = PcmUnderrun::Mode::Silence)
        : id(id), capacity(std::max(48000u, reserve)), queue(capacity, clock, 48, mode),
          target(std::max(MinReserve, reserve)), prepare(target.load()), render(std::move(render)),
          worker([this] { produce(); }) {
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "ALSA source attached id=%llu reserve_frames=%u clock=%s",
                   (unsigned long long)id, target.load(), clock == Clock::Live ? "live" : "local");
    }

    ~AlsaMixSource() {
        stop = true;
        ++wake; wake.notify_one();
        worker.join();
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "ALSA source detached id=%llu played=%llu buffered=%u missing=%llu",
                   (unsigned long long)id, (unsigned long long)queue.position(), queue.buffered(), (unsigned long long)missing);
    }

    // RT: забрать доступное, не дожидаясь декодера. Время следующей записи задаёт позиция DAC.
    void mix(float* out, unsigned frames, const StreamMixTiming& clock) {
        // ALSA запрашивает несколько квантов подряд ещё до запуска DAC. Даем производителю
        // весь заданный запас на первый блок, не продвигая позицию дорожки в это время.
        // Начинаем с границы кванта. При запасе 144 не запрашиваем 6 кадров посреди пятого блока.
        if (prepare && clock.quantum && !originUs.load())
            prepare += (clock.quantum - prepare % clock.quantum) % clock.quantum;
        const auto start = std::min(frames, prepare);
        prepare -= start;
        originUs = clock.firstUs + duration(start + prepare) - duration(queue.position());
        generation = clock.generation;
        if (frames > start) {
            const auto first = queue.position();
            const auto lost = queue.mix(out + 2 * start, frames - start);
            if (lost) {
                if (!missing.load()) firstShortage = first + frames - start - lost;
                missing += lost;
            }
        }
        const auto reserve = target.load();
        if (queue.buffered() <= reserve - reserve / 3) request();
    }

    // GUI: увеличить запас сразу, уменьшить по мере чтения, без сброса уже готового PCM.
    bool setReserve(unsigned frames) {
        if (frames < MinReserve || frames > capacity) {
            DEBUG_WARN(DEBUG_CATEGORY_CALL, "ALSA source invalid reserve id=%llu frames=%u capacity=%u",
                       (unsigned long long)id, frames, capacity);
            return false;
        }
        const auto previous = target.exchange(frames);
        if (frames > previous && originUs.load()) request();
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "ALSA source reserve id=%llu old=%u new=%u", (unsigned long long)id, previous, frames);
        return true;
    }

    StreamMixBuffer status() const {
        const auto origin = originUs.load();
        const auto next = queue.next(), at = queue.position();
        const auto ready = next > at ? unsigned(next - at) : 0;
        return {target.load(), ready, capacity - ready, at, next, missing.load(), origin ? origin + duration(next) : 0};
    }

    // GUI: вызывать при опросе диагностики устройства.
    void report() {
        const auto lost = missing.load();
        if (lost != reported) {
            DEBUG_WARN(DEBUG_CATEGORY_CALL, "ALSA source underrun id=%llu missing_frames=%llu first_missing_at=%llu buffered=%u reserve=%u",
                       (unsigned long long)id, (unsigned long long)(lost - reported), (unsigned long long)firstShortage,
                       queue.buffered(), target.load());
            reported = lost;
        }
    }
private:
    static int64_t duration(uint64_t frames) { return int64_t(frames * 1000 / 48); }
    void request() {
        if (!requested.exchange(true)) { ++wake; wake.notify_one(); }
    }
    void produce() {
        unsigned seen = 0;
        while (!stop.load()) {
            wake.wait(seen);
            seen = wake.load();
            requested = false;
            if (stop.load()) break;
            // За проход готовим не больше одного запаса. Даже после длинной паузы
            // микшер продолжает работать, очередь сама удаляет просроченный префикс.
            const auto reserve = target.load();
            unsigned left = reserve - std::min(reserve, queue.buffered());
            while (left && !stop.load()) {
                std::array<float, 960 * 2> pcm{};
                const auto n = std::min(left, 960u);
                const auto first = originUs.load() + duration(queue.next());
                const auto now = std::chrono::steady_clock::now().time_since_epoch();
                const auto lead = first - std::chrono::duration_cast<std::chrono::microseconds>(now).count();
                render(pcm.data(), n, {StreamMixOutput::Alsa, n, generation.load(), first, first, std::max<int64_t>(0, lead)});
                if (queue.write(pcm.data(), n) != n) {
                    DEBUG_ERROR(DEBUG_CATEGORY_CALL, "ALSA source queue overflow id=%llu frames=%u", (unsigned long long)id, n);
                    break;
                }
                left -= n;
            }
        }
    }
    const uint64_t id;
    const unsigned capacity; // Не перевыделяется при изменении цели.
    MixPcmQueue queue; // Одна очередь на источник, без общей блокировки.
    std::atomic<unsigned> target;
    unsigned prepare; // Начальное упреждение только этой дорожки.
    Render render;
    std::atomic<int64_t> originUs{0}; // Привязка нулевого кадра к часам устройства.
    std::atomic<uint64_t> generation{0}, missing{0};
    uint64_t firstShortage = 0; // Публикуется при первом увеличении missing, далее неизменна.
    std::atomic<unsigned> wake{0}; // Номер запроса пополнения, ожидание только у производителя.
    uint64_t reported = 0; // Счётчик уже выведенных в лог пропусков, только GUI.
    std::atomic<bool> stop{false}, requested{false};
    std::thread worker;
};
