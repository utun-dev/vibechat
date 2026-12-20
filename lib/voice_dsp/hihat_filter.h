/* Экспериментальный спектральный фильтр стенда. Работает в одном DSP-потоке
 * с 480-кадровыми блоками @ 48 кГц, до RTLA. Референс — interleaved stereo. */
#pragma once

#include <array>
#include <cstdint>
#include <memory>

#include "hihat_alignment.h"
#include "mumble_echo.h"

namespace voice_dsp {

constexpr unsigned HihatBands = 8, SpectrumBins = 241;

struct HihatConfig {
    int fft = 960, startHz = 4000, delayMs = 29, maxDb = 18;
    bool armed = false, enabled = true, autoDelay = true;
    int marginMs = 3; // Временной запас с каждой стороны управляющего всплеска.
    bool valid() const;
};

/* Единственная конфигурация выбранного пресета чата; стенд может менять параметры эксперимента. */
inline constexpr HihatConfig microphonePreset() { return {960, 4000, 29, 25, true, true, true, 3}; }

struct SpectrumColumn {
    // Значения 0..255 соответствуют диапазону -100..0 dBFS на общей шкале.
    std::array<std::array<uint8_t, SpectrumBins>, 3> level{};
    std::array<float, HihatBands> attenuation{};
    uint64_t step = 0; // Номер шага в сеансе. Пропущенные шаги обозначаются в GUI пробелами.
    unsigned hop = 480;
    HihatAlignmentStatus alignment;
};

class HihatFilter {
public:
    using Mono = std::array<float, MumbleFrame>;
    explicit HihatFilter(const HihatConfig& config);
    ~HihatFilter();
    bool valid() const;
    std::array<float, HihatBands> cutDb() const; // Фактический срез последнего шага по полосам.
    HihatAlignmentStatus alignment() const; // Только DSP-поток.
    unsigned latencyFrames() const; // Алгоритмическая задержка dry и wet одинакова.
    void loseReference(); // Сбрасывает детектор и историю референса, но сохраняет непрерывный PCM.
    void reset(); // Очищает аудиоисторию; порядковый номер спектрограммы не сбрасывается.

    // raw и clean относятся к тому же блоку, что и reference с учётом задержки Speex.
    // nextReference — следующий stereo-блок, если уже есть (для запаса по атаке при малом лаге).
    // Возвращает задержанный сигнал после A/B или задержанный raw при полном обходе.
    const Mono& process(const int16_t* raw, const int16_t* clean, const int16_t* reference, bool enabled, bool bypass,
                        const int16_t* nextReference = nullptr);

    // Вызвать после process и попытки submit. half=0,1 для 480 FFT, иначе только 0.
    SpectrumColumn spectrum(const Mono& sent, unsigned half);
    void skipSpectra(); // Блок не поставлен в очередь RTLA или нет действительной пары.
    void report(uint64_t plotDrops, uint64_t txMissed, double txAgeMs);

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};

} // namespace voice_dsp
