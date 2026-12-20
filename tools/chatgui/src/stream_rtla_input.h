/* Приём RTLA для desktop-публикации. Preview и UDP без микрофона работают по таймеру.
 * С микрофоном готовый UDP читается в штатном потоке кодирования и добавляется после входного компрессора. */
#pragma once

#include "engine.h"
#include <functional>

class StreamRtlaInput {
public:
    enum class Mode { Off, Preview, Network, Mix };
    using Receive = std::function<void(const int16_t* stereo, unsigned frames, int64_t firstUs, uint64_t route, bool gap)>;
    struct Status {
        rtla::AudioStatus audio; // Состояние сокета и статистика входящих источников.
        int discoveryError = 0; // Ошибка discovery не мешает заданному вручную адресу.
        bool startFailed = false; // Не удалось запустить worker или ядро RTLA.
    };

    explicit StreamRtlaInput(Receive receive);
    ~StreamRtlaInput();
    static rtla::Config defaults(); // Только RX; порт отличен от порта VST по умолчанию.
    rtla::Config config() const;
    std::string setConfig(rtla::Config config); // Возвращает ошибку, не меняя действующих настроек.
    Status status() const;
    void clearCounters();

    // GUI. Меняет владельца playout. Возврат из setMode гарантирует завершение callback предыдущего маршрута.
    void setMode(Mode mode, uint64_t route);

    // Только encoder. Читает UDP для порции захвата без ожидания. При false выходные массивы не надо использовать.
    bool read(float* left, float* right, unsigned frames, uint64_t route);

    // Добавляет UDP к уже обработанному interleaved stereo PCM. Ограничивает амплитуду после сложения.
    static void add(int16_t* stereo, const float* left, const float* right, unsigned frames);

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};
