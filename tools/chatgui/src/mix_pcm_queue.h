/* Отдельная очередь источника 48 кГц, stereo float. Один производитель вызывает write(),
 * один выход вызывает mix(). Обе позиции идут от начала одного сеанса, в кадрах на канал.
 * Выход не ждёт производителя. Clock задаёт судьбу опоздавших отсчётов при нехватке PCM.
 * Создавать до подключения к микшеру, освобождать после отключения обоих участников. */
#pragma once
#include "pcm_underrun.h"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <vector>

class MixPcmQueue {
public:
    enum class Clock { Live, Local }; // Live пропускает просроченный PCM, Local сохраняет каждый отсчёт.
    // frames — ёмкость дорожки. fade — длина сглаживания краёв разрыва в кадрах.
    explicit MixPcmQueue(unsigned frames, Clock clock = Clock::Live, unsigned fade = 48,
                         PcmUnderrun::Mode mode = PcmUnderrun::Mode::Silence)
        : capacity(std::max(1u, frames)), clock(clock), gap(mode, fade), pcm(size_t(capacity) * 2) {}

    uint64_t position() const { return played.load(); } // Первый ещё не прозвучавший кадр.
    uint64_t next() const { return written.load(); } // Позиция следующего кадра производителя.
    unsigned buffered() const { // Готовые к воспроизведению кадры. Для производителя это верхняя оценка.
        const auto end = next(), at = position();
        return end > at ? unsigned(end - at) : 0;
    }
    unsigned writable() const { return capacity - buffered(); } // Минимум свободных кадров, без учёта просроченных.

    // Передать последовательный PCM. Возвращает число принятых кадров, включая просроченный префикс.
    // При нехватке места оставшийся хвост принадлежит производителю до следующего write().
    unsigned write(const float* in, unsigned frames) {
        const auto at = position(), start = next();
        const unsigned late = start < at ? unsigned(std::min<uint64_t>(at - start, frames)) : 0;
        const unsigned used = start > at ? unsigned(start - at) : 0;
        const auto count = std::min(frames - late, capacity - used);
        const unsigned index = unsigned((start + late) % capacity);
        const auto first = std::min(count, capacity - index);
        std::copy_n(in + 2 * late, 2 * first, pcm.data() + 2 * index);
        std::copy_n(in + 2 * (late + first), 2 * (count - first), pcm.data());
        written.store(start + late + count);
        return late + count;
    }

    // Только consumer. При восстановлении пропустить готовый устаревший префикс, вернув число кадров.
    unsigned discard(unsigned frames) {
        const auto count = std::min(frames, buffered());
        if (count) played.store(position() + count);
        return count;
    }

    // Прибавить готовую часть к общему миксу, при нехватке сохранить остальные источники.
    // Возвращает длину недобора независимо от подмены. Только в Live она занимает время источника.
    unsigned mix(float* out, unsigned frames) {
        const auto at = position();
        const auto count = std::min(frames, buffered());
        const auto index = unsigned(at % capacity);
        const auto first = std::min(count, capacity - index);
        gap.mixMedia(out, pcm.data() + 2 * index, first);
        if (count > first) gap.mixMedia(out + 2 * first, pcm.data(), count - first);
        if (count < frames) gap.mixLocal(out + 2 * count, frames - count);
        played.store(at + (clock == Clock::Live ? frames : count));
        return frames - count;
    }
private:
    const unsigned capacity; // В кадрах, независимо от аппаратного кванта.
    const Clock clock;
    PcmUnderrun gap; // Только consumer, применяется до суммирования.
    std::vector<float> pcm; // Кольцо с чередованием L/R, выделено один раз.
    alignas(64) std::atomic<uint64_t> played{0}; // Только микшер меняет позицию выхода.
    alignas(64) std::atomic<uint64_t> written{0}; // Только источник публикует полностью записанные кадры.
};
