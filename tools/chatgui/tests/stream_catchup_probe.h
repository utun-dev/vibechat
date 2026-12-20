/* Только Linux test_stream_view. Один писатель на кольцо (микшер или lock плеера).
 * GUI выгружает готовые записи. Ни файлового ввода-вывода, ни ожидания на аудиопотоке. */
#pragma once
#include "../../../src/stream/stream_reserve.h"
#include <atomic>
#include <cstdint>

namespace catchup_test {
inline std::atomic<bool> enabled{false}; // Включается только сетевым прогоном.
inline std::atomic<int64_t> pausePcmUntil{0}; // Монотонная граница запрета подачи новых пакетов в PCM, мкс.
inline std::atomic<int64_t> decoderStart{0}, decoderEnd{0}; // Фактический интервал остановки декодера.

template<class T, unsigned size = 8192> struct Ring {
    T slots[size]{};
    std::atomic<unsigned> write{0}, read{0}, lost{0};

    // Полное кольцо регистрирует потерю и делает прогон невалидным.
    void put(const T& value) {
        const auto n = write.load(std::memory_order_relaxed);
        if (n - read.load(std::memory_order_acquire) == size) { ++lost; return; }
        slots[n % size] = value;
        write.store(n + 1, std::memory_order_release);
    }
    // Забрать один зафиксированный срез из GUI, вернуть false при ошибке приёмника.
    template<class Sink> bool drain(Sink sink) {
        const auto end = write.load(std::memory_order_acquire);
        for (auto n = read.load(std::memory_order_relaxed); n != end; ++n)
            if (!sink(slots[n % size])) return false;
        read.store(end, std::memory_order_release);
        return true;
    }
};

// Подача, вход в ожидание или снимок часов. Время и позиции в мкс, скорость в тысячных долях.
struct Video {
    int64_t at, pts, edge, position, reserve, target, floorAge, offset, shift;
    uint64_t frame;
    unsigned queued;
    int tempo, waiting, input, kind; // input — ожидание индекса, kind 0/1/2 — наблюдение/показ/пауза.
};
struct Audio {
    int64_t at, pts, edge, fed, target, lead, interval; // Монотонные часы, PTS и длительности в мкс.
    uint64_t dropped, mirror, paul, silence, dsp, slow, gain, late; // Накопительные счётчики за сессию.
    unsigned frames, before, floor, history, media, tail, window; // Кадры 48 кГц.
    int request, refill;
};
// Срез реальных столбиков с потока плеера, включая решение до передачи его часам.
struct Reserve {
    int64_t at, delivery, audioHold, videoHold;
    stream_reserve_histogram audio, video;
};
inline Ring<Reserve, 256> reserves;
inline Ring<Video> video;
inline Ring<Audio> audio;
}
