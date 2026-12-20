/* Worker общего микрофонного тракта. Аппаратные callbacks только передают копии PCM.
 * Capture/Reference могут приходить одновременно. Stop требует отключить producers до разрушения.
 * Consumer получает обработанные кадры на DSP-потоке. Каждый блок сохраняет исходные ADC метаданные. */
#pragma once

#include <memory>
#include <functional>
#include "audio_capture.h"
#include "audio_reference_gap.h"
#include "miniaudio.h"

class MicCaptureDsp {
public:
    using Consumer = std::function<void(const AudioCapture::Frame&)>;
    enum class ReferenceSource { System, App, Direct, PulseMonitor };
    // Pause закрывает приём опоры до SameDevice (совпали ID обоих устройств) или NewDevice.
    enum class ReferenceChange { CheckMode, Pause, SameDevice, NewDevice };
    MicCaptureDsp();
    ~MicCaptureDsp();
    bool start(unsigned channels, uint64_t session, Consumer consumer);
    void stop(bool retainEcho = false); // Переоткрытие того же входа в этой сессии может оставить фильтр до следующего start().
    // periodChanged отмечает первый пакет АЦП после смены аппаратного периода того же устройства.
    void capture(const AudioCapture::Frame& frame, bool periodChanged = false);

    /* Стерео 48 кГц, firstUs — время первого сэмпла на ЦАП. gap описывает границу перед этим PCM.
     * nullptr — неизвестный сигнал. После короткого XRUN того же прямого выхода DSP сохраняет выученное эхо. */
    void reference(const int16_t* pcm, unsigned frames, int64_t firstUs, uint64_t route, AudioReferenceGap gap,
                   ReferenceSource source, bool measured = false);

    void referenceSilence(int64_t firstUs, ReferenceSource source = ReferenceSource::App); // Штатный останов микшера, не пропажа данных loopback.
    void setSharedPulseCaptureRoute(uint64_t route); // Ключ микрофона того же физического PCM, 0 — отдельные часы.
    // Поток владельца, после отсоединения прежнего источника. Граница проходит в очереди перед новым PCM.
    void setExclusiveReference(bool enabled, ReferenceChange change = ReferenceChange::CheckMode);
    void setReferenceExpected(bool expected); // Когда нет backend, не ждать истечения срока каждой пары.
    void setBandMeterEnabled(bool enabled); // Локальное измерение энергии, без изменения PCM.
    static void setStages(unsigned flags); // Общие настройки всех активных микрофонных трактов.
    static bool stagesEnabled(); // Нужна ли обработка PCM перед выдачей микрофона в эфир.

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};

/* Loopback выбранного системного маршрута. Own context переживает асинхронное закрытие capture. */
class MicLoopback {
public:
    MicLoopback() = default;

    ~MicLoopback() { close(); }

    bool open(ma_backend backend, const ma_device_id& selected, MicCaptureDsp& dsp, uint64_t sharedCaptureRoute = 0);
    void close();

    bool running() { return m_device && ma_device_is_started(m_device.get()); }

private:
    std::unique_ptr<ma_context> m_context;
    std::unique_ptr<ma_device> m_device;
    std::atomic<bool> m_gap{false};
    uint64_t m_monitorRoute = 0; // Ожидаемый monitor, смена маршрута отключает режим общей фазы.
    MicCaptureDsp* m_dsp = nullptr; // Валиден до close().
};
