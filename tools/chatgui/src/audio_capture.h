/* Общий desktop-захват PCM s16/48кГц. Объект — GUI-подписка, Session владеет AudioDevice;
 * Один выбранный вход открывается один раз. У звонка, рации и трансляции свои слоты, рекордеры могут делить вход.
 * Stream может переоткрыть вход с новым профилем. В Linux выбор backend действует всю аппаратную сессию.
 * Управление и ready/stopped — GUI-поток, Callback — аппаратный поток, где допустимо только быстро скопировать PCM.
 * ready/stopped подготавливают/освобождают потребителя и не должны реентерабельно менять подписки.
 * close/closeAsync отсоединяют свой callback с ожиданием его окончания; оставшийся потребитель сохраняет устройство. */
#pragma once
#include "audio_path.h"
#include <QString>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <atomic>
#include <thread>
#include "voice_dsp/aec_band_meter.h"

class AudioCapture {
public:
    enum class Role { Stream, Radio, Call, Recorder, Meter, StreamPreview, Latency, Compressor, Count };
    enum class Measurement { None, AecBand }; // Локальные уровни до AEC / после RES на обработанных блоках.
    struct Frame {
        const int16_t* pcm; // Заимствованный interleaved PCM на время callback; возможен nullptr при отсутствии данных.
        unsigned frames; // Число PCM-фреймов на канал, не число отдельных int16_t.
        int channels; // Фактические каналы подписки после fallback, частота всегда 48000Гц.
        int64_t timeUs; // Монотонное время первого физического PCM-фрейма в микросекундах, измеренное либо оценённое.
        uint64_t route; // Идентификатор физического маршрута из диагностики backend.
        bool measured, missing; // Достоверность аппаратного времени и признак отсутствующих данных (не цифровой тишины).
        bool gapBefore; // Перед первым сэмплом в блоке backend потерял PCM.
        unsigned lostBefore = 0; // Точное число потерянных кадров, если его сообщает backend.
        int64_t captureEstimateUs = 0; // Оценка АЦП для диагностики, 0 при отсутствии снимка.
        bool aecClockMissing = false; // Backend сообщил ненадёжное время; PCM передаём без референса.
        std::optional<voice_dsp::AecBandEnergy> aecBand{}; // 10 мс синхронно с обработанным PCM.
    };
    /* Фактические выходные/native каналы; true разрешает Callback, false оставляет подписку для повтора prepare через recover.
     * Может вызываться до запуска backend; успешная подготовка сама по себе не гарантирует поступление PCM. */
    using Ready = std::function<bool(int channels, int nativeChannels)>;
    /* Заимствованный Frame нужно обработать синхронно; PCM/ссылку на аргумент после callback не хранить. */
    using Callback = std::function<void(const Frame&)>;
    using Decision = std::function<void(bool ready)>; // GUI: итог запуска при отложенном открытии; close отменяет callback.
    AudioCapture() = default;

    explicit AudioCapture(Measurement measurement) : m_measurement(measurement) {}

    ~AudioCapture(); // close с ожиданием собственного close worker; SoundManager context ещё должен быть жив.
    AudioCapture(const AudioCapture&) = delete;
    AudioCapture& operator=(const AudioCapture&) = delete;
    /* Заменяет прежнюю подписку: input — ID SoundManager, пустой при open выбирает известный default текущего списка.
     * channels — запрос 1/2 с fallback до mono, tag — диагностический ID сессии. Все три callbacks обязательны.
     * ready/stopped запускают/останавливают ресурсы потребителя, stopped следует только после успешного ready.
     * ultraLowLatency задаёт профиль Stream; в Linux маршрут независим от профиля и выбирается в SoundManager.
     * decision получает результат отложенного открытия, в том числе освобождения PCM и диалога в Linux.
     * preview — при старте эфира передать объект превью этого владельца, даже если он пока без подписки.
     * Работающая Session передаётся без закрытия. Для нового превью или старта с decision драйвер открывается в фоне.
     * testDirect — Linux: режим новой аппаратной сессии для проверки черновика настроек; пусто берёт общий выбор.
     * Возвращает running() после первой попытки: false может оставить subscribed() для периодического recover.
     * Если слот занят или общий backend переоткрывается, подписка не создаётся; closing() блокирует замену старой. */
    bool open(const QString& input, Role role, int channels, uint64_t tag, Ready ready,
              std::function<void()> stopped, Callback callback, bool ultraLowLatency = false, Decision decision = {},
              std::optional<bool> testDirect = {}, AudioCapture* preview = nullptr);
    /* Общие блоки DSP для Call/Radio/Stream/Compressor. Recorder/Meter получают raw PCM.
     * Публикует только настройки, действующие с очередной границы DSP-кадра. */
    static constexpr std::array<const char*, 6> micStageKeys = {
        "mic_echo_enabled", "mic_speex_postfilter_enabled", "mic_spikes_enabled",
        "mic_vad_compressor_enabled", "mic_vad_growth_enabled", "mic_output_compressor_enabled"
    };
    static void setMicStages(const std::array<bool, 6>& enabled);
    /* GUI, до open или в эфире. Если передан monitor и все фильтры выключены, Stream LC3plus получает
     * исходные порции сразу. DSP параллельно вызывает monitor только для индикации. Пустой monitor
     * возвращает синхронные 10-мс блоки, например для гейта по уровням. Остальные подписки не меняются. */
    void setStreamChunks(Callback monitor);
    bool streamChunks() const { return m_chunks; } // Внутри основного callback или из GUI.
    void close(); // Join собственного close worker, detach и синхронное закрытие последнего backend; повтор безопасен.

    /* Detach и stopped выполняются сразу в GUI; освобождение последней Session передаётся собственному worker.
     * Пока worker занят, повтор ничего не делает; объект и SoundManager context должны пережить его завершение. */
    void closeAsync();
    bool closing() const; // Собственный close worker либо переоткрытие общего backend для подстройки буфера.
    void recover(); // GUI периодически повторяет открытие/подготовку с учётом backoff и восстановления устройства.

    /* Подписка может существовать без работающей аппаратуры; running требует также ready и запущенное устройство. */
    bool subscribed() const { return bool(m_session); }

    bool running() const;
    bool awaitingDecision() const; // Ждём открытия драйвера, освобождения PCM или ответа на диалог.
    void retryNow();
#ifdef __linux__
    static void retrySelectedDirect(); // GUI: повторить Direct ALSA для текущего входа с предупреждением.
#endif
    bool captureTimedOut() const; // Подготовленная подписка не получила настоящий PCM >=1с; сама её не закрывает.
    static audio_path::Device captureInfo(); // GUI: активный микрофон, включая локальное измерение.
    static bool busyForLatencyTest(); // GUI: уже есть подписчик микрофона, которому могут помешать звуковые метки.
private:
    const Measurement m_measurement = Measurement::None;
    struct Session;
    std::shared_ptr<Session> detach(); // Отключает свой слот/колбэк, вызывает stopped, отдаёт владение Session без её закрытия.
    std::shared_ptr<Session> m_session; // Общая Session выбранного входа; статический реестр хранит только weak_ptr.
    std::thread m_closeThread; // Временно владеет отсоединённой Session при closeAsync.
    std::atomic<bool> m_closeDone{true}; // Worker отпустил Session; thread может ещё требовать join.
    Ready m_ready; // GUI-подготовка потребителя при открытии/восстановлении.
    std::function<void()> m_stopped; // GUI-остановка подготовленного потребителя после завершения callback.
    Callback m_callback; // Аппаратная доставка PCM после успешного ready.
    Callback m_monitor; // Параллельная индикация DSP при передаче малых порций.
    bool m_chunks = false; // Меняется только при отключённом слоте, основной callback всегда имеет одного производителя.
    std::shared_ptr<Decision> m_decision; // Queued completion хранит weak_ptr, поэтому не переживает detach.
    Role m_role = Role::Radio; // Выбранный слот текущей подписки.
    unsigned m_slot = 0;
    int m_requestedChannels = 1;
    uint64_t m_tag = 0;
    bool m_prepared = false; // ready успешно выполнен и должен быть уравновешен stopped.
};
