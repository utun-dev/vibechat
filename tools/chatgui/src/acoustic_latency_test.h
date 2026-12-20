/* Локальная акустическая проверка выбранной пары устройств. Один объект на запуск, только GUI.
 * Вызвать start, затем updateMeasurements по таймеру до остановки. Удаление выключает сигнал и закрывает оба устройства. */
#pragma once
#include "acoustic_loop.h"
#include "audio_capture.h"
#include "sound_manager.h"

class AcousticLatencyTest {
public:
    ~AcousticLatencyTest();
    // ID из настроек, пустые означают default. Linux mode 0 — системный, 1 — прямой выход, 2 — оба прямых.
    // Непустая строка из start или updateMeasurements описывает ошибку, после неё следует освободить объект.
    QString start(const QString& playback, const QString& capture, int mode);
    QString updateMeasurements(); // Проверить запуск и работу устройств, обновить статистику без ожидания метки.
    void finish(); // Выключить сигнал, закрыть устройства, собрать последний снимок. Повтор безопасен.
    bool running() const { return enabled.load(); }
    const AcousticLoop::Stats& stats() const { return latest; } // Последний снимок, до очередного updateMeasurements.
    unsigned probes() const { return loop.probes(); }
    audio_path::Device playbackInfo() const { return output.playbackInfo(); }
    qint64 elapsed() const { return clock.elapsed(); } // Миллисекунды с запуска, включая открытие.
private:
    QString fail(const char* reason);
    void logStats() const;
    AcousticLoop loop; // Живёт дольше обоих callbacks.
    AcousticLoop::Stats latest;
    SoundManager output; // Отдельный экземпляр для черновика маршрута, без смены системных настроек.
    AudioCapture input;
    QString inputId, outputId; // Зафиксированные при запуске ID.
    bool directIn = false, directOut = false, attached = false;
    QElapsedTimer clock;
    qint64 progressAt = 0, loggedAt = 0; // Последний прогресс обоих устройств и последняя сводка.
    uint64_t checkedIn = 0, checkedOut = 0; // Контроль остановки callbacks.
    uint64_t generation = 0; // Публикуется один раз перед enabled, запрещает метки после смены выхода.
    std::atomic<bool> enabled{false};
};
