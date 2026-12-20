/* Отдельный событийный выход Low Latency. GUI меняет маршрут асинхронно, producer вызывает wake после публикации PCM.
 * Process выполняется только в потоке устройства. render вызывается с блокировкой состояния плеера. */
#pragma once

#include "../transport/stream_audio_device.h"
#include "pcm_underrun.h"
#include "stream_mix_reserve.h"
#include "stream_audio_envelope.h"
#include "stream_audio_reserve_history.h"
#include "../../../src/stream/stream_playback_audio.h"
#include "../../../src/stream/stream_catchup.h"
#include <array>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>

class StreamAudioOutput {
public:
    static constexpr unsigned framesPerMs = 48;
    struct Position {
        uint64_t frames = 0, silence = 0;
        uint64_t playLimit = UINT64_MAX; // Серверный выход ограничивает экстраполяцию уже прочитанным PCM.
        int64_t playedPts = -1, floorAgeUs = -1; // Позиция и история запаса по подтверждённым часам устройства.
        unsigned deviceFrames = 0, mediaDeviceFrames = 0, inputLimit = 0, gaps = 0;
        bool catchup = false, draining = false;
        PcmUnderrun::Stats fill{}; // Подмены до отправки в устройство, отдельно от аппаратных XRUN.

        // Сколько полученного звука декодировать, включая очередь устройства. Старт и refill ждут только inputLimit.
        unsigned prepareLimit() const { return preparation; }
        unsigned preparation = 0;
    };
    using Process = std::function<void(StreamAudioOutput&)>;
    using Available = std::function<void(bool)>;
    using Reference = std::function<void(bool selected, const int16_t*, unsigned, int64_t, bool hardware)>;
    using Timing = std::function<void(const stream_latency_sample&)>;
    using Diagnostic = std::function<void(const stream_latency_event&)>;

    explicit StreamAudioOutput(PcmUnderrun::Mode mode = PcmUnderrun::Mode::PaulStretch) : m_gap(mode) {}
    ~StreamAudioOutput();
    StreamAudioOutput(const StreamAudioOutput&) = delete;
    StreamAudioOutput& operator=(const StreamAudioOutput&) = delete;

    // preferAlsa пробует соответствующий hw PCM на Linux, затем выбранный системный выход.
    bool start(uint64_t id, ma_backend backend, const ma_device_id* device, Process process, Available available, Reference reference = {},
               Timing timing = {}, Diagnostic diagnostic = {}, bool preferAlsa = false);

    void suspend(); // Закрыть устройство в его потоке до следующего start, без ожидания GUI.
    void stop(); // Завершить поток и дождаться его при уничтожении владельца.
    void wake();
    void reset(); // Асинхронно выбросить очередь прежней media generation.

    unsigned initialReserve() const { return m_initialReserve.load(); } // Рабочая порция, опубликованная до Available(true).

    // Цель догона не может быть ниже рабочего запаса событийного WASAPI.
    unsigned effectiveTargetFrames(unsigned selected) const;

    // Для GUI: ёмкость текущего выхода в PCM-кадрах при 48 кГц, 0 без рабочего снимка.
    unsigned capacityFrames() const { return m_capacityFrames.load(std::memory_order_relaxed); }

    // Только Process: позволяет отложить вызов render при занятом состоянии плеера.
    bool deadlineMode() const { return m_deadlineDepth != 0; }

    // Только Process после render. Следующая порция будет запрошена без ожидания периода устройства.
    bool immediateRender() const { return !m_waitMs && !m_deadlineAt; }

    void deferDeadline();

    // targetFrames — фиксированная цель, не считая более высокого минимума, если его требует выход.
    Position render(stream_playback_audio* audio, int64_t now, bool present, bool ended, float volume,
                    int64_t livePts = -1, unsigned targetFrames = 40 * framesPerMs, int64_t holdUs = 0);

    static int64_t startPts(int64_t key, int64_t livePts, unsigned reserve);

private:
    struct Route {
        uint64_t viewer;
        ma_backend backend;
        std::optional<ma_device_id> device;
        unsigned target;
        bool preferAlsa;
        Process process;
        Available available;
        Reference reference;
        Timing timing;
        Diagnostic diagnostic;
    };
    void run();
    void clear();
    void deviceFailed(); // Оповестить плеер и переоткрыть выход, при отказе deadline вернуться к выбранному backend.
    void clearGap(); // Сбросить метки реального разрыва.
    void reportGap(stream_playback_audio* audio, int64_t now, bool confirmed);
    enum Catchup { startup, endedTrack, refill, gap, unknownTiming, envelope, live };
    void setCatchup(Catchup reason);
    void publishTiming(const struct stream_audio_device_state& state, uint64_t played, bool pulse);
    void closeWake();
    unsigned deviceLimit(const struct stream_audio_device_state& state) const;
    unsigned initialFrames(const struct stream_audio_device_state& state) const;
    void planDeadline(int64_t now, unsigned queued, unsigned target, bool ready);
    void publishPulseReference(const struct stream_audio_device_state& state, uint64_t written);
    void savePulseReference(uint64_t written, unsigned accepted);

    std::thread m_thread;
    std::mutex m_routeLock;
    std::condition_variable m_routeWake;
    std::optional<Route> m_pendingRoute; // GUI публикует, только worker применяет между открытиями.
    bool m_suspended = false;
    std::atomic<bool> m_run{false}, m_reset{false};
    std::atomic<intptr_t> m_wake{-1};
    std::atomic<unsigned> m_initialReserve{0};
    std::atomic<unsigned> m_wasapiReserveFloor{0};
    std::atomic<unsigned> m_capacityFrames{0};
    ma_backend m_backend = ma_backend_null, m_activeBackend = ma_backend_null;
#ifdef __linux__
    bool m_preferAlsa = false; // Предпочтение на текущее открытие, сбрасывается при отказе устройства.
#endif
    ma_device_id m_id{};
    bool m_selected = false, m_hasActual = false;
    uint64_t m_viewer = 0;
    unsigned m_target = 40 * framesPerMs;
    Process m_process;
    Available m_available;
    Reference m_reference;
    Timing m_timing;
    Diagnostic m_diagnostic;

    stream_audio_device* m_device = nullptr;
    StreamAudioEnvelope m_envelope;
    stream_catchup::FloorHistory m_floorHistory;
    stream_mix_reserve::Preparation m_prepare;
    PcmUnderrun m_gap; // Учитывает только принятый устройством префикс.
    std::array<float, 1920 * 2> m_local{};
    StreamAudioReserveHistory m_pcmHistory; // Остаток реального PCM до и внутри устройства за последние 2 с.
    Position m_position;
    std::array<int16_t, 1920 * 2> m_pcm{};
    std::array<int16_t, 1920 * 2> m_raw{};
    uint64_t m_localEnd = 0; // Конец последней локальной вставки на шкале устройства.
    bool m_sourceGap = false;
    // Удерживаем PCM до подтверждения серверного чтения, чтобы задержка prebuf не смещала AEC reference.
    std::array<int16_t, 8192 * 2> m_pulseReference{};
    uint64_t m_pulseReferenceRead = 0;
    std::array<stream_playback_audio_marker, 16> m_markers{};
    unsigned m_markerCount = 0;
    stream_latency_event m_recovery{};
    uint64_t m_recoveryFrame = 0;
    unsigned m_eofFade = 0, m_fadedTail = 0;
    enum Resume { continuous, afterGap, afterRefill } m_resume = continuous;
    unsigned m_selectedFrames = 0, m_effectiveFrames = 0;
    Catchup m_catchup = startup;
    float m_gain = 0;
    int64_t m_lastWake = 0, m_previousWake = 0, m_lastWrite = 0, m_endAt = 0, m_gapAt = 0, m_emptyWithPcm = 0;
    int64_t m_gapReadyAt = 0, m_gapFirstWrite = 0;
    int64_t m_deviceRefilledAt = 0;
    int64_t m_referenceEnd = 0, m_statsAt = 0, m_maxWakeGap = 0;
    int64_t m_suspectAt = 0, m_suspectUntil = 0;
    unsigned m_writeNoProgress = 0;
    unsigned m_deadlineDepth = 0, m_deadlineLockMisses = 0; // Рабочее заполнение hw PCM и пропуски доступа к состоянию.
    unsigned m_deadlinePcmReserve = STREAM_ALSA_DEADLINE_RING; // Готовый PCM перед устройством, повышается для длинных пакетов.
    int64_t m_deadlineAt = 0;
    bool m_pulseTimingKnown = false;
    int64_t m_clockBase = -1;
    unsigned m_waitMs = 20;
    bool m_started = false, m_needStart = false, m_watch = false;
    bool m_refilling = false; // Пауза по явному запросу запаса, не входит в историю выпадений.
    bool m_refillDrained = false;
};
