/* Мост от аудиоколбэка к виджету. Один подписанный источник, один GUI-читатель.
 * Снять подписку синхронно перед clear или уничтожением. Быстрые удары доступны через drain,
 * не дожидаясь загрузки и выполнения ONNX. Модели работают в отдельном потоке. */
#pragma once
#include "music_analysis.h"
#include "../../../cgathui_common/mp3/mp3_spectrum_tap.h"
#include "../audio_event_queue.h"
#include <thread>
#include <functional>

namespace Music {
class Stream {
public:
    explicit Stream(QString directory);
    ~Stream();
    Mp3SpectrumTap::Observer observer(); // Копирует вход float stereo 48 кГц, ожидания в колбэке нет.
    void microphone(const int16_t* pcm, unsigned frames, int channels, int64_t timeUs, uint64_t route, bool gap) noexcept;
    void clear(); // GUI, только при отключённом источнике.
    // GUI, на каждом тике. После newSegment отсчёт начинается с нуля. drums вызывается на каждом окне 5 мс.
    void drain(const std::function<void()>& newSegment, const std::function<void(const DrumFrame&)>& drums,
               const std::function<void(const Result&)>& result);
    int64_t startUs() const { return firstUs; }
    int64_t endUs() const { return nextUs; }
    bool ready() const { return loaded.load(); }
    bool failed() const { return fault.load(); }
private:
    struct Input {
        std::array<float, 1920> data{};
        int64_t at;
        uint64_t epoch;
        unsigned frames;
        bool gap;
    };
    struct Block {
        std::array<float, 1920> data{};
        Features features;
        int64_t index = 0;
        uint64_t session = 0;
    };
    void copy(const float* stereo, const int16_t* mic, unsigned frames, int channels, int64_t us, uint64_t epoch, bool gap) noexcept;
    void run(std::stop_token stop, const QString& directory);
    void reset();
    AudioEventQueue<Input, 96> audio;
    AudioEventQueue<Block, 128> work; // 2,4 с PCM для трекера при долгом вызове ONNX. Разделяем только последний полный пакет.
    AudioEventQueue<Result, 40> output;
    std::atomic<unsigned> lost{0};
    std::atomic<bool> loaded{false}, fault{false};
    uint64_t session = 0, route = 0;
    int64_t firstUs = 0, nextUs = 0;
    Block block;
    unsigned filled = 0, rejected = 0; // Пропуски очереди трекера для сводного лога.
    Percussion detector;
    std::atomic<bool> wake{false}; // Сигнал о новом PCM или остановке без опроса в простое.
    std::jthread worker; // Уничтожается первой, до очередей.
};
}
