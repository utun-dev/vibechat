/* Общий сетевой Opus-приёмник. Push поставляет блоки, mix добавляет PCM в стереовыход. */
#pragma once

#include "mp3_spectrum_tap.h"
#include <cstdint>
#include <memory>
#include <span>

namespace Mp3NetworkAudio {
using Bytes = std::span<const uint8_t>;
inline constexpr uint64_t Rate = 48000, BlockFrames = Rate / 10, FadeFrames = Rate * 150 / 1000;
inline constexpr unsigned OpusFrames = 960, OpusPerBlock = BlockFrames / OpusFrames, MaxBlocks = 216, MaxOpus = 294;
inline constexpr unsigned PreSkip = 312; // Opus AUDIO, 48 kHz.
inline constexpr uint64_t ReserveFrames = Rate * 50 / 1000; // 50 мс PCM вперёд после текущей порции вывода.
inline constexpr uint64_t ScheduledStartUs = 500000, MaxFutureStartUs = 2000000;
inline constexpr int DefaultDuckDb = 10, MaxDuckDb = 60, DefaultDuckHoldMs = 700, MaxDuckHoldMs = 3000;

struct Timeline {
    uint64_t generation, origin, end; // PCM 48 кГц, позиции в исходном треке после приведения частоты.
    int64_t localAnchor; // Локальное монотонное время (мкс), соответствующее origin.
    unsigned preSkip; // Алгоритмическая задержка Opus в PCM.
    bool scheduled = false; // Anchor нового трека относится к моменту выхода звука, а не вызову микшера.
};

struct StereoPeaks { float left = 0.f, right = 0.f; };

class Sink {
public:
    explicit Sink(uint64_t historyFrames = 0); // Локальный сдвиг вправо по времени может потребовать уже выданный PCM.
    ~Sink();

    // Заменить ожидающий поток, оставив играющий до готовности нового. first — начальный индекс блока.
    void begin(const Timeline& timeline, uint64_t first);
    void align(uint64_t generation, int64_t localAnchor); // Обновление поправки часов без сброса декодера.
    bool push(uint64_t generation, uint64_t index, Bytes encoded); // Только следующий блок известного поколения.
    uint64_t nextBlock() const; // ACK непрерывной последовательности ожидающего либо играющего потока.
    void stop(); // Отменить ожидание, плавно закончить играющий остаток.
    void reprime(); // Перенастроить часы выхода без сброса сетевого декодера и готовых блоков.
    void setVolume(float volume); // Цель усиления 0..1, плавно для уже звучащего PCM.
    void setVadDuck(int depthDb, int holdMs); // Настройки только этого MP3-клиента. 0 дБ отключает эффект.

    // Добавить stereo PCM. firstUs — часы спектра, presentationUs — время выхода в сетевой шкале (0 означает now).
    // peaks — опциональный пик блока до громкости.
    void mix(float* out, unsigned frames, int64_t now, int64_t firstUs, uint64_t outputGeneration, StereoPeaks* peaks = nullptr,
             int64_t presentationUs = 0);
    struct Activation {
        uint64_t generation, frame, lateUs;
        unsigned reserveMs;
        bool fadeIn; // Применили входящую огибающую к новому потоку.
    };
    Activation activation() const; // Последний переход только если нового ожидающего потока нет. generation=0 иначе.
    uint64_t playingGeneration() const; // 0, пока новый буфер не выбран микшером.
    bool ready(uint64_t generation) const; // Новый буфер уже выбран микшером.
    bool idle() const; // Нет активного звука и незавершённого затухания.
    void observeMusic(Mp3SpectrumTap::Observer observer); // GUI, {} синхронно снимает подписку на PCM.
    Mp3SpectrumTap& spectrum(); // GUI: PCM только этого слушателя после crossfade, до громкости.
    Mp3SpectrumTap::Status readSpectrum(int64_t now, Mp3SpectrumTap::Window& window); // GUI: окно из текущих Opus-буферов PCM.
    struct State;
private:
    std::unique_ptr<State> m_state;
};
}
