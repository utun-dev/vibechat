/* Обёртка одного miniaudio capture/playback device: управление — GUI, data/notification — backend-поток.
 * init/start создают и запускают устройство, pause сохраняет backend, close выполняет stop/uninit/join.
 * closeAsync сразу отсоединяет device от GUI, но callback может идти до завершения worker: context, объект
 * и состояние callback должны жить до closing()==false либо возврата close. Деструктор вызывает close.
 * needsRecovery только определяет/логирует причину; переоткрытие и вызовы retry организует владелец. Диагностика — call/aec. */
#pragma once

#include "audio_path.h"
#ifdef __linux__
#include "alsa_queue_jitter.h"
#endif
#include "miniaudio.h"
#include "audio_buffer_tuning.h"
#include "audio_reference_gap.h"
#include <QElapsedTimer>
#include <atomic>
#include <functional>
#include <thread>
#include <memory>
#ifdef UTUN_PIPEWIRE_CAPTURE
class PipeWireCapture;
#endif
#ifdef _WIN32
#include "../transport/wavert_audio.h"
#endif

class AudioDevice {
public:
    /* Заимствованные in/out в формате/канальности config и число фреймов на канал; быстрое выполнение в backend-потоке. */
    using Callback = std::function<void(const void*, void*, unsigned int)>;
    using Reference = std::function<void(const int16_t*, unsigned, int64_t, AudioReferenceGap)>;
    AudioDevice();
    ~AudioDevice();
    AudioDevice(const AudioDevice&) = delete;
    AudioDevice& operator=(const AudioDevice&) = delete;
    /* Linux/PulseAudio: запрашивает период 10мс, обнуляя periodSizeInFrames; для остальных backend/ОС ничего не меняет. */
    static void requestLowLatency(ma_context* context, ma_device_config& config);
    enum class WaveRtMode { Preferred, Disabled, Required }; // Required проверяет прямой маршрут без запуска WASAPI.
    /* Закрывает прежнее устройство и вызывает ma_device_init без start; false при closing/нет context/отказе backend.
     * context заимствован до окончания uninit; role — стабильная NUL-строка на время жизни AudioDevice, session — ID диагностики.
     * Копия config получает собственные data/notification/pUserData/noFixedSizedCallback и адаптированный период.
     * Подбор буфера сохраняется для того же backend/type/session/role/выбранного ID; callback хранится до close. */
    bool init(ma_context* context, ma_device_config config, const char* role, uint64_t session, Callback callback,
              Reference reference = {}, WaveRtMode waveRt = WaveRtMode::Preferred);

    /* Запускает подготовленное устройство и отсчёт прогресса; false при отсутствии device/ошибке start.
     * Ошибка backend закрывает device и назначает retryLater; повторный вызов не объявлен идемпотентным. */
    bool start();
    bool exclusiveOutput() const;
#ifdef UTUN_PIPEWIRE_CAPTURE
    /* Пробует открыть именованный общий вход из локального PA-контекста через PipeWire.
     * channels — один либо два канала s16/48 кГц. При false можно вызвать обычный init с тем же callback. */
    bool initPipeWireCapture(ma_context*, const ma_device_id*, unsigned channels, const char* role, Callback callback);
    bool usingPipeWireCapture() const { return bool(m_pipeWire); } // Граф уже работает, start разрешает выдачу после prepare.
#endif
#ifdef __linux__
    /* Аппаратный ALSA-выход stereo/48k, через общий deadline writer. ID относится к системному контексту. */
    bool initExclusiveOutput(ma_context*, const ma_device_id*, Callback, Reference, int& error);
#endif
    ma_result lastResult() const { return m_lastResult; } // Последний результат init/start, сохраняется после close.

    void pause(); // ma_device_stop без uninit; ошибка закрывает device. needsRecovery после pause видит stopped.
    void close(); // Join close worker и uninit оставшегося device, затем очистка callback/route; повтор безопасен.

    /* Передаёт uninit в worker, initialized немедленно становится false; повтор при closing ничего не делает.
     * При невозможности создать thread закрывает синхронно; сохранённый callback освобождается только после uninit. */
    void closeAsync();

    bool closing() const { return !m_closeDone.load(std::memory_order_acquire); }

    bool captureTimedOut() const; // После start capture: >=1с без настоящего PCM (missing=false); цифровая тишина считается данными.

    /* GUI: true для stopped, отсутствия callback-прогресса >=1с либо увеличения периода после повторных XRUN.
     * Потребляет накопленные уведомления/обновляет политику буфера, не является чистым запросом состояния. */
    bool needsRecovery(bool* defaultChanged = nullptr); // При переносе default Windows выставляет флаг для переоткрытия прежнего backend.

    bool resizingBuffer() const { return m_resizePending; } // После needsRecovery(): переоткрытие с увеличенным буфером.

    bool retryReady() const; // Нет device/close worker и истёк отложенный срок по m_clock.
    void retryLater(); // Обычный backoff 250..2000мс; для resize снимает флаг и разрешает немедленное открытие.
    void retryNow(); // Обнуляет срок, возвращает начальный backoff; устройство не открывает.
    bool initialized() const;
    bool started() const;
    bool playbackReady() const; // GUI: выход запущен, прошёл хотя бы один callback после start, не считая предзаполнения.
    unsigned captureChannels() const; // Число каналов физического входа до конвертации.
    bool usingWaveRt() const;
    int64_t wasapiOutputEstimateUs(int64_t& queueUs) const; // Padding и converter; отдельно padding. -1 вне валидного снимка.
#ifdef _WIN32
    WaveRtOpenFailure waveRtOpenFailure() const { return m_waveRtOpenFailure; } // Последний init, включая переход на WASAPI.
#endif
    audio_path::Device pathInfo() const; // GUI, только при открытом устройстве.
    unsigned nativePeriodFrames() const; // Период устройства в его PCM-кадрах, 0 если устройство закрыто.

    ma_device* device() const { return m_device; } // Заимствован до close/closeAsync/init; используется управляющим потоком.

    /* Атомарные диагностические значения последнего callback, доступны при живом объекте из других потоков.
     * time — время первого фрейма, мкс steady clock (из backend либо оценка); после close часть значений сохраняется. */
    int64_t callbackTimeUs() const { return m_callbackTime.load(std::memory_order_relaxed); }

    unsigned waveRtGeneration() const { return m_waveRtGeneration.load(std::memory_order_relaxed); }

    unsigned waveRtRingFrames() const { return m_waveRtRingFrames.load(std::memory_order_relaxed); }

    unsigned waveRtTargetFrames() const { return m_waveRtTargetFrames.load(std::memory_order_relaxed); }

    uint64_t callbackMissedFrames() const { return m_callbackMissedFrames; } // Только в WaveRT render callback, остаток после FIFO и готового блока.

    int64_t captureEstimateUs() const { return m_captureEstimate.load(std::memory_order_relaxed); }

    bool captureAecClockMissing() const { return m_captureAecClockMissing.load(std::memory_order_relaxed); }

    bool timingMeasured() const { return m_timingMeasured.load(std::memory_order_relaxed); }

    uint64_t route() const { return m_route.load(std::memory_order_relaxed); }

    bool captureMissing() const { return m_captureMissing.load(std::memory_order_relaxed); }

    bool takeCaptureGap() { return m_captureGap.exchange(false, std::memory_order_relaxed); } // Из callback с действительным PCM после XRUN.

    bool takePlaybackGap() { return m_playbackGap.exchange(false, std::memory_order_relaxed); }

    unsigned takeCaptureLost() { return m_captureLost.exchange(0, std::memory_order_relaxed); }
private:
    static void data(ma_device* device, void* out, const void* in, ma_uint32 frames); // Публикует время/route/прогресс и зовёт callback.
    static void notification(const ma_device_notification* event); // Только atomic-флаги interruption и счётчик XRUN.
    ma_device* m_device = nullptr; // Владелец ma_device; при closeAsync временно передаётся worker.
#ifdef UTUN_PIPEWIRE_CAPTURE
    std::unique_ptr<PipeWireCapture> m_pipeWire; // Общий вход для низкой задержки вместо ma_device.
    unsigned m_pipeWireChannels = 0; // Каналы исходного узла, до преобразования.
    bool m_pipeWireStarted = false; // Потребители готовы к приёму PCM.
#endif
#ifdef _WIN32
    std::unique_ptr<WaveRtAudio> m_waveRt;
    WaveRtOpenFailure m_waveRtOpenFailure = WaveRtOpenFailure::None;
    std::thread m_waveRtFeeder;
    std::atomic<bool> m_feeding{false};
    intptr_t m_feederStop = 0;
    bool m_waveRtStarted = false, m_waveRtSettingAtOpen = false;
    unsigned m_waveRtCaptureChannels = 0;
    bool startWaveRt();
    void stopWaveRt();
#endif
#ifdef __linux__
    struct AlsaOutput;
    std::unique_ptr<AlsaOutput> m_alsaOutput;
    AlsaQueueJitter m_alsaJitter; // Прямой вход или выход, у каждого устройства своя история.
#endif
    Callback m_callback; // Доступен backend до окончания uninit, затем очищается.
    const char* m_role = "audio"; // Заимствованная стабильная метка, также часть ключа настройки буфера.
    QElapsedTimer m_clock; // Общая монотонная шкала retry/recovery/подбора периода, мс.
    std::atomic<unsigned> m_lastChunk{0}, m_dmaTarget{0}; // Последняя порция PCM и цель прямого вывода.
    unsigned m_dmaRing = 0, m_dmaPeriod = 0;
    uint64_t m_framesAtStart = 0; // GUI: снимок счётчика PCM после успешного запуска backend.
    std::atomic<uint64_t> m_frames{0}; // Прогресс всех data callbacks в PCM-фреймах.
    std::atomic<int64_t> m_callbackTime{0}; // Время первого фрейма последнего callback, мкс.
    uint64_t m_callbackMissedFrames = 0;
    std::atomic<int64_t> m_captureEstimate{0}; // Оценка для диагностики, независимо от PTS.
    std::atomic<bool> m_captureAecClockMissing{false}; // QPC WASAPI отсутствует у текущего блока.
    std::atomic<bool> m_timingMeasured{false}; // Backend предоставил аппаратный снимок времени.
    std::atomic<uint64_t> m_route{0}; // Физический route последнего callback, 0 после close.
    std::atomic<bool> m_captureMissing{false}; // Backend отметил отсутствие capture-данных.
    std::atomic<bool> m_captureGap{false}; // Потеря PCM перед ближайшим исправным блоком.
    std::atomic<bool> m_playbackGap{false}; // XRUN до ближайшего референса выхода.
    std::atomic<unsigned> m_captureLost{0}; // Число кадров разрыва WaveRT, передаётся ближайшим callback.
    std::atomic<int64_t> m_captureProgress{0}; // Время start/последнего настоящего capture PCM, steady clock мкс.
    std::thread m_closeThread; // Выполняет ma_device_uninit и освобождение callback при closeAsync.
    std::atomic<bool> m_closeDone{true}; // close worker закончил доступ к объекту/context.
    uint64_t m_reportedRoute = 0; // Последний залогированный route, GUI.
    int m_reportedTiming = -1; // Последний залогированный режим времени, -1 до первого отчёта.
    std::atomic<bool> m_suspended{false}; // Interruption от backend, пока true отсутствие callback не считается простоем.
    std::atomic<unsigned> m_bufferGlitches{0}; // XRUN с предыдущего опроса needsRecovery.
    uint64_t m_pendingGlitches = 0; // Сумма XRUN до очередного диагностического отчёта.
    qint64 m_glitchReportAt = -5000; // Время последнего отчёта, мс m_clock.
    AudioBufferTuning m_bufferTuning; // Подобранный период и история повторных XRUN.
    std::atomic<unsigned> m_waveRtGeneration{0}, m_waveRtRingFrames{0}, m_waveRtTargetFrames{0};
    ma_result m_lastResult = MA_SUCCESS;
    ma_device_id m_bufferDeviceId{}; // Копия явного ID в ключе подбора, если m_bufferSelected.
    ma_backend m_bufferBackend = ma_backend_null; // Backend ключа подбора.
    ma_device_type m_bufferType = ma_device_type_capture; // Направление ключа подбора.
    uint64_t m_bufferSession = 0; // Session ID ключа подбора.
    bool m_bufferKeyValid = false, m_bufferSelected = false, m_resizePending = false; // Ключ готов, ID явный, нужен resize-reopen.
    uint64_t m_seenFrames = 0; // Прогресс предыдущего GUI-опроса.
    qint64 m_progressAt = 0, m_retryAt = 0; // Последний прогресс/срок retry, мс m_clock.
    int m_retryDelay = 250; // Следующий backoff, удваивается до 2000мс, сбрасывается при прогрессе/явном retryNow.
};
